// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

// dna3tools::DNAConversion
//
// Conversion helpers between the DNA binary format (dna::Reader / dna::Writer)
// and the DNA3 schema (dna3::Fragment). Byte-equal round-trip requires a
// deterministic DNA writer and a lossless DNA3 counterpart for every field.

#include <dna3tools/Report.h>

#include <dna/BinaryStreamReader.h>
#include <dna/BinaryStreamWriter.h>
#include <dna/Defs.h>
#include <dna/Reader.h>
#include <dna/layers/BehaviorReader.h>
#include <dna/layers/BehaviorWriter.h>
#include <dna/layers/DefinitionReader.h>
#include <dna/layers/DefinitionWriter.h>
#include <dna/layers/DescriptorReader.h>
#include <dna/layers/DescriptorWriter.h>
#include <dna/layers/GeometryReader.h>
#include <dna/layers/GeometryWriter.h>
#include <dna/layers/HeaderReader.h>
#include <dna/layers/HeaderWriter.h>
#include <dna/layers/JointBehaviorMetadataReader.h>
#include <dna/layers/JointBehaviorMetadataWriter.h>
#include <dna/layers/MachineLearnedBehaviorExtReader.h>
#include <dna/layers/MachineLearnedBehaviorExtWriter.h>
#include <dna/layers/MachineLearnedBehaviorReader.h>
#include <dna/layers/MachineLearnedBehaviorWriter.h>
#include <dna/layers/RBFBehaviorReader.h>
#include <dna/layers/RBFBehaviorWriter.h>
#include <dna/layers/TwistSwingBehaviorReader.h>
#include <dna/layers/TwistSwingBehaviorWriter.h>
#include <dna/types/Aliases.h>

#include "dna3tools/Activity.h"
#include "dna3tools/Containers.h"
#include "dna3tools/DescriptorConventions.h"
#include "dna3tools/FormatOrder.h"
#include "dna3tools/Ids.h"
#include "dna3tools/Loss.h"
#include "dna3tools/ReportAccess.h"
#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Schema.h>
#include <dna3/Views.h>
#include <dna3/types/Aliases.h>
#include <dna3/views/AnimatedMapMappings.h>
#include <dna3/views/AnimatedMaps.h>
#include <dna3/views/BlendShapeChannels.h>
#include <dna3/views/DeltaBlockProxy.h>
#include <dna3/views/DeltaBlocks.h>
#include <dna3/views/DeltaGroups.h>
#include <dna3/views/Descriptor.h>
#include <dna3/views/GUIControls.h>
#include <dna3/views/GUIs.h>
#include <dna3/views/Joints.h>
#include <dna3/views/Meshes.h>
#include <dna3/views/RawControls.h>

#include <n2io/Macros.h>
#include <pma/MemoryResource.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3tools {

// The read-only handle of a read-write acquisition: a query that must
// neither create the unit nor mark it dirty.
template<template<class> class TView>
TView<dna3::ReadOnly> asConst(const TView<dna3::ReadWrite>& view) {
    return view;
}

// Copy a UTF-8 string from a DNA StringView into a DNA3 Buffer<char>.
// False, nothing written, where the buffer refuses the resize.
inline bool writeStringToBuffer(n2io::Buffer<char> buf, const char* src, std::size_t len) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const bool claimed = buf.resize(static_cast<n2io::LengthType>(len));
    N2IO_IGNORE_USELESS_CAST_POP
    if (!claimed) {
        return false;
    }
    // Written through the handle the resize just re-captured.
    if (len > 0u) {
        std::memcpy(buf.data(), src, len);
    }
    return true;
}

inline bool writeStringToBuffer(n2io::Buffer<char> buf, const av::StringView& src) {
    return writeStringToBuffer(std::move(buf), src.data(), src.size());
}

// The words of a flat pool's refusal: the pass sizing the pool, its lists,
// whose they are ahead of the owner's number, what they state, and the
// 32-bit holder named with its article.
struct PoolOffsetWords {
    const char* pass;
    const char* lists;
    const char* owner;
    const char* elements;
    const char* offset;
};

// Whether a flat pool of `total` elements, counted in 64 bits from lengths
// the file states, is addressed by 32-bit offsets.
inline bool poolOffsetHolds(std::uint64_t total) {
    return total <= std::numeric_limits<std::uint32_t>::max();
}

// The gate ahead of the resizes of a flat pool its lists address by 32-bit
// offsets: false, reported, where the lists of owner `owner` state together
// `total` elements, more than the offset holds.
bool poolOffsetWidthGate(const PoolOffsetWords& pool, std::uint32_t owner, std::uint64_t total);

// The length of the vector records a mesh's planar components zip into: the
// shortest component's.
inline std::size_t zippedLengthOf(av::ConstArrayView<float> xs, av::ConstArrayView<float> ys, av::ConstArrayView<float> zs) {
    return std::min(xs.size(), std::min(ys.size(), zs.size()));
}

enum class NumVerticesSource : std::uint8_t {
    Positions,
    SkinWeights,
    TargetIndices,
    // A blend-shape target names vertex index 0xFFFFFFFF, which a count one
    // past the widest would hold: the count is the widest.
    WidestLength,
    None,
};

struct MeshNumVertices {
    std::uint32_t numVertices;
    NumVerticesSource source;
};

// The vertex count of a DNA mesh, which DNA states nowhere: its positions'
// where it has any; else its skin weights' where it has any; else, where
// its blend-shape targets name any vertex, their greatest vertex index + 1
// (at most the widest count), a lower bound; else 0. Each length is asked
// only where those before it are 0: `numPositions()`, `numSkinVertices()`
// and `targetsEnd()`, the greatest vertex index + 1, 0 for none.
template<class TNumPositions, class TNumSkinVertices, class TTargetsEnd>
MeshNumVertices numVerticesInOrder(TNumPositions&& numPositions, TNumSkinVertices&& numSkinVertices, TTargetsEnd&& targetsEnd) {
    const std::uint64_t positions = numPositions();
    if (positions != 0u) {
        return MeshNumVertices{static_cast<std::uint32_t>(positions), NumVerticesSource::Positions};
    }
    const std::uint32_t skinVertices = numSkinVertices();
    if (skinVertices != 0u) {
        return MeshNumVertices{skinVertices, NumVerticesSource::SkinWeights};
    }
    const std::uint64_t end = targetsEnd();
    constexpr std::uint64_t widest = std::numeric_limits<std::uint32_t>::max();
    if (end > widest) {
        return MeshNumVertices{static_cast<std::uint32_t>(widest), NumVerticesSource::WidestLength};
    }
    return MeshNumVertices{static_cast<std::uint32_t>(end),
                           end != 0u ? NumVerticesSource::TargetIndices : NumVerticesSource::None};
}

// The vertex count of DNA mesh `mesh`, its positions' the components
// zipped. The import and its merge guard read a DNA mesh's vertex count
// here alone, and the skin and the blend-shape deltas the import authors
// are fitted to it.
MeshNumVertices numVerticesOf(const dna::GeometryReader& reader, std::uint16_t mesh);

// The vertex count the DNA import would state of `mesh` reading the lists
// of it that every unit of `fragment` holds.
MeshNumVertices numVerticesOf(const dna3::Fragment& fragment, n2io::PersistentId mesh);

// The influence cap an import stores of a mesh whose file states `stated`
// and whose widest vertex holds `widestSpan` influences: the stated cap,
// raised to the widest span where the file states less (real DNA files do),
// never lowered. Every import, merge guard and compare of a legacy mesh's
// cap judges it by this rule alone.
inline std::uint32_t storedInfluenceCap(std::uint32_t stated, std::uint32_t widestSpan) {
    return std::max(stated, widestSpan);
}

// Appends "mesh M N <relation> T" to the mesh list of a report entry.
inline void tallyMesh(impl::String& tally, std::uint16_t mesh, std::size_t past, const char* relation, std::size_t total) {
    char entry[64];
    std::snprintf(entry,
                  sizeof(entry),
                  "%smesh %u %zu %s %zu",
                  tally.empty() ? "" : ", ",
                  static_cast<unsigned>(mesh),
                  past,
                  relation,
                  total);
    tally.append(entry);
}

// The one MeshSkinInfluencesPastMaximum entry naming the `format` file whose
// stated caps storedInfluenceCap raised, `raised` their tallyMesh list
// "mesh M S to W" in that file's mesh numbering; none raised records nothing.
// The step that raises a cap reports it, once a mesh and a file, so the two
// merge orders of a DNA and its RDF report alike.
void reportInfluenceCapsRaised(Report& report,
                               const char* format,
                               const impl::String& raised,
                               const pma::PolyAllocator<char>& alloc);

// The most influences one vertex of DNA mesh `mesh` holds, of the vertices
// below `numVertices` (numVerticesOf's count, past which the import drops a
// vertex).
std::uint32_t widestInfluenceSpanOf(const dna::GeometryReader& reader, std::uint16_t mesh, std::uint32_t numVertices);

// The most influences one vertex of `mesh` holds in a skin `fragment` stores.
std::uint32_t widestInfluenceSpanOf(const dna3::Fragment& fragment, n2io::PersistentId mesh);

// The answer of an import to a step the engine refused: false, reported as
// "<pass>: <what> refused; the import refuses".
inline bool passRefused(const char* pass, const char* what) {
    std::fprintf(stderr, "%s: %s refused; the import refuses\n", pass, what);
    return false;
}

// Sets a GUI-to-raw or animated map entry's band from a legacy file's (from,
// to), the two swapped where from is past to: both evaluators swap such a
// band and read nothing else of the entry otherwise. True when it swapped.
template<class TEntry>
bool setBand(TEntry* entry, float from, float to) {
    const bool reversed = from > to;
    entry->fromValue = reversed ? to : from;
    entry->toValue = reversed ? from : to;
    return reversed;
}

// The one BandsStatedReversed entry for the entries of `table` setBand
// swapped; none swapped records nothing.
inline void reportBandsStatedReversed(Report& report, const char* table, const impl::DroppedIndices& swapped) {
    if (swapped.numIndices == 0u) {
        return;
    }
    char note[200];
    std::snprintf(note,
                  sizeof(note),
                  "%s: entries %zu..%zu (%zu) state a band with from past to; stored with from and to swapped, as both "
                  "evaluators read them",
                  table,
                  swapped.first,
                  swapped.last,
                  swapped.numIndices);
    addNote(report, Report::Code::BandsStatedReversed, note);
}

dna3::TranslationMeasure translationMeasureToDNA3(dna::TranslationUnit u);
dna::TranslationUnit translationMeasureFromDNA3(dna3::TranslationMeasure u);

dna3::RotationMeasure rotationMeasureToDNA3(dna::RotationUnit u);
dna::RotationUnit rotationMeasureFromDNA3(dna3::RotationMeasure u);

dna3::FaceWinding faceWindingToDNA3(dna::FaceWindingOrder u);
dna::FaceWindingOrder faceWindingFromDNA3(dna3::FaceWinding u);

// A file predating the descriptor extension states its defaults.
const char* dnaDescriptorConventionUnknown(const dna::DescriptorReader& reader);

// Archetype / gender enums as string tags in the metadata KV soup; tags match
// the DNA enum spelling so the reverse parses them back via strcmp.
const char* archetypeToString(dna::Archetype a);
dna::Archetype archetypeFromString(const char* s, std::size_t n);
const char* genderToString(dna::Gender g);
dna::Gender genderFromString(const char* s, std::size_t n);

// A rotation-sign record is authored when every component is positive or
// negative; a zeroed component is the unauthored default.
inline bool rotationSignsAuthored(const tdm::rot_sign& signs) {
    const auto authored = [](tdm::rot_dir d) { return d == tdm::rot_dir::negative || d == tdm::rot_dir::positive; };
    return authored(signs.x) && authored(signs.y) && authored(signs.z);
}

// Append a (key, value) pair to the parallel KV metadata arrays; false, with
// nothing written, when a resize refuses (a non-Mutable backing, a refused
// grow).
bool appendMetadataKV(dna3::Descriptor<dna3::ReadWrite>& desc, const char* key, const char* value);

// Emit per-LOD index lists, deduplicating identical lists (mirrors
// dna::Writer::copyLODIndices): LODs sharing a list emit ONE array + a
// mapping entry. `finestLOD` is the first LOD an export states, of these
// lists as of every per-LOD datum of a layer export taking it: LOD L is
// written at index L - finestLOD and the LODs below it are left out.
template<class IndicesSetter, class MappingSetter>
inline void emitLODIndicesWithDedup(const pma::Vector<pma::Vector<std::uint16_t>>& perLodIndices,
                                    std::uint16_t finestLOD,
                                    IndicesSetter setIndices,
                                    MappingSetter setMapping) {
    auto unique = impl::makeVec<pma::Vector<std::uint16_t>>(pma::PolyAllocator<char>{perLodIndices.get_allocator()});
    const auto stated = fromFinestLOD(perLodIndices, finestLOD);
    std::uint16_t nextIndex = 0;
    for (std::uint16_t lod = 0; lod < stated.size(); ++lod) {
        const auto& indices = stated[lod];
        bool found = false;
        for (std::uint16_t i = 0; i < unique.size(); ++i) {
            if (unique[i] == indices) {
                setMapping(lod, i);
                found = true;
                break;
            }
        }
        if (!found) {
            setIndices(nextIndex, indices.data(), static_cast<std::uint16_t>(indices.size()));
            setMapping(lod, nextIndex);
            unique.push_back(indices);
            ++nextIndex;
        }
    }
}

// The lowest-detail LOD whose prefix lists row `row` of a behavior section
// under `lods`, its non-increasing LOD prefix table of one entry per LOD;
// for a row the LOD 0 prefix lists.
inline std::uint16_t prefixLodOf(av::ConstArrayView<std::uint16_t> lods, std::size_t row) {
    std::uint16_t lod = 0;
    for (std::size_t L = 1; L < lods.size() && row < lods[L]; ++L) {
        lod = static_cast<std::uint16_t>(L);
    }
    return lod;
}

// The LOD prefix tables the legacy reader leaves unjudged - the blend-shape
// channels' and the animated maps'; a joint group's table of another length
// it refuses - as the import reads them. lods[L] is the length of a
// section's row prefix at LOD L: a well-formed table holds one entry per
// LOD, or none where the section is absent.
class LODPrefixTables {
public:
    // `family` leads the table's report entries, `section` names it in a
    // refusal.
    struct Table {
        const char* family;
        const char* section;
        av::ConstArrayView<std::uint16_t> stated;
        av::ConstArrayView<std::uint16_t> read;

        bool readAbsent() const {
            return read.size() != stated.size();
        }
    };

    explicit LODPrefixTables(const dna::BehaviorReader& reader) :
        reader_{&reader},
        numLODs_{reader.getLODCount()} {
    }

    bool wellFormed(av::ConstArrayView<std::uint16_t> lods) const {
        return lods.size() == 0u || lods.size() == numLODs_;
    }

    av::ConstArrayView<std::uint16_t> blendShapeChannels() const {
        return blendShapeChannelsTable().read;
    }

    av::ConstArrayView<std::uint16_t> animatedMaps() const {
        return animatedMapsTable().read;
    }

    std::array<Table, 2> tables() const {
        return {{blendShapeChannelsTable(), animatedMapsTable()}};
    }

private:
    // `carriesRow` is asked of a malformed table listing no row alone.
    template<class CarriesRowFn>
    av::ConstArrayView<std::uint16_t> asRead(av::ConstArrayView<std::uint16_t> stated, CarriesRowFn&& carriesRow) const {
        const auto listsRow = [](std::uint16_t rows) { return rows != 0u; };
        const bool asStated = wellFormed(stated) || std::any_of(stated.begin(), stated.end(), listsRow) || carriesRow();
        return asStated ? stated : av::ConstArrayView<std::uint16_t>{};
    }

    Table blendShapeChannelsTable() const {
        const auto stated = reader_->getBlendShapeChannelLODs();
        return Table{"blendShapeChannels", "blend-shape channel", stated, asRead(stated, [this]() {
                         return reader_->getBlendShapeChannelInputIndices().size() != 0u ||
                                reader_->getBlendShapeChannelOutputIndices().size() != 0u;
                     })};
    }

    Table animatedMapsTable() const {
        const auto stated = reader_->getAnimatedMapLODs();
        return Table{"animatedMaps", "animated map", stated, asRead(stated, [this]() {
                         return reader_->getAnimatedMapInputIndices().size() != 0u ||
                                reader_->getAnimatedMapOutputIndices().size() != 0u ||
                                reader_->getAnimatedMapFromValues().size() != 0u ||
                                reader_->getAnimatedMapToValues().size() != 0u ||
                                reader_->getAnimatedMapSlopeValues().size() != 0u ||
                                reader_->getAnimatedMapCutValues().size() != 0u;
                     })};
    }

    const dna::BehaviorReader* reader_;
    std::uint16_t numLODs_;
};

// A legacy per-LOD index listing as owner LOD (the greatest LOD listing
// the object; none: the chunk that states no LOD, LOD == numLODs) and, when asked
// for, listed LODs (ascending, each once) per object. An index past the
// table and a repeat within one LOD's list are malformed input, never
// reproduced by the round trip: the indices past the table are one Loss
// entry of `kind`, the repeats one more. `ownerLod` enters all -1 and
// `listedLods` empty.
template<class IndicesFn>
inline void gatherLegacyLodListing(std::uint16_t numLODs,
                                   std::uint16_t numObjects,
                                   IndicesFn getIndicesForLOD,
                                   pma::Vector<std::int32_t>& ownerLod,
                                   pma::Vector<pma::Vector<n2io::UnitId>>* listedLods,
                                   const char* kind,
                                   Report& report) {
    impl::DroppedIndices droppedListEntries;
    std::size_t repeatedListEntries = 0;
    for (std::uint16_t lod = 0; lod < numLODs; ++lod) {
        const auto idx = getIndicesForLOD(lod);
        for (std::size_t i = 0; i < idx.size(); ++i) {
            const std::uint16_t g = idx[i];
            if (g >= numObjects) {
                droppedListEntries.add(g);
                continue;
            }
            // LODs ascend, so the owner LOD so far is the last LOD that listed g.
            if (ownerLod[g] == static_cast<std::int32_t>(lod)) {
                ++repeatedListEntries;
                continue;
            }
            ownerLod[g] = static_cast<std::int32_t>(lod);
            if (listedLods != nullptr) {
                (*listedLods)[g].push_back(lod);
            }
        }
    }
    if (repeatedListEntries != 0u) {
        char note[192];
        std::snprintf(note,
                      sizeof(note),
                      "%s: malformed DNA - %zu per-LOD list entries repeat an index within one LOD's list; each object "
                      "listed once per LOD, the repeats dropped",
                      kind,
                      repeatedListEntries);
        addNote(report, Report::Code::LODListIndexRepeated, note);
    }
    if (droppedListEntries.numIndices != 0u) {
        char note[192];
        std::snprintf(note,
                      sizeof(note),
                      "%s: malformed DNA - %zu per-LOD list entries name indices %zu..%zu past the %u objects; dropped",
                      kind,
                      droppedListEntries.numIndices,
                      droppedListEntries.first,
                      droppedListEntries.last,
                      static_cast<unsigned>(numObjects));
        addNote(report, Report::Code::LODListIndexPastObjects, note);
    }
    for (std::uint16_t g = 0; g < numObjects; ++g) {
        if (ownerLod[g] < 0) {
            ownerLod[g] = static_cast<std::int32_t>(numLODs);
        }
    }
}

// Per-LOD object population from a legacy per-LOD index listing (blend-shape
// channels): placed at the owner LOD, a listing that is not the placement's
// activity kept as the object's DNA LOD set. A unit's table is rewritten
// from its first slot and the slots past it take ids assigned in DNA-g
// order: `pid.ordinal() == g` holds over a fragment that held no object of
// the table, and is not given over any other. False when a grow or a
// record refuses; the caller names the step. `table` is the id table
// `getView` reads.
template<class IndicesFn, class NameFn, class ViewFn>
inline bool convertPerLodObjects(dna3::Fragment& fragment,
                                 n2io::UnitType table,
                                 std::uint16_t numLODs,
                                 std::uint16_t numObjects,
                                 IndicesFn getIndicesForLOD,
                                 NameFn getName,
                                 ViewFn getView,
                                 const char* kind,
                                 Report& report,
                                 const pma::PolyAllocator<char>& alloc) {
    const std::uint32_t kTotalLods = numLODs + 1u;  // 32-bit: 0xFFFF + 1 does not wrap
    pma::Vector<std::int32_t> ownerLod(numObjects, -1, alloc);
    auto listedLods = impl::makeVec<pma::Vector<n2io::UnitId>>(alloc);
    listedLods.resize(numObjects);
    gatherLegacyLodListing(numLODs, numObjects, getIndicesForLOD, ownerLod, &listedLods, kind, report);
    pma::Vector<std::uint16_t> perLodLen(kTotalLods, 0, alloc);
    auto perLodGlobals = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);
    perLodGlobals.resize(kTotalLods);
    for (std::uint16_t g = 0; g < numObjects; ++g) {
        const auto L = static_cast<std::uint16_t>(ownerLod[g]);
        auto view = getView(L);
        const std::uint16_t slot = perLodLen[L];
        auto ids = view.ids();
        if (!ids.resize(slot + 1u)) {
            return false;
        }
        auto names = view.names();
        if (!names.resize(slot + 1u)) {
            return false;
        }
        if (!writeStringToBuffer(names[slot], getName(g))) {
            return false;
        }
        perLodLen[L] = static_cast<std::uint16_t>(slot + 1u);
        perLodGlobals[L].push_back(g);
    }
    for (std::uint32_t lod = 0; lod < kTotalLods; ++lod) {
        const auto& globals = perLodGlobals[lod];
        for (std::size_t slot = 0; slot < globals.size(); ++slot) {
            const auto pid = asConst(getView(static_cast<std::uint16_t>(lod))).ids()[slot];
            if (!recordListing(fragment, Format::DNA, table, lod, numLODs, pid, listedLods[globals[slot]])) {
                return false;
            }
        }
    }
    return true;
}

// Appends each object behind the slots already present in the unit of the
// LOD listing it (the chunk that states no LOD for none) and hands back the assigned
// PIDs; appended PIDs get ordinals after the existing ones, preserving
// DNA-g order under the reverse's ordinal sort. For objects the caller has
// gated to one LOD at most: the placement is the listing, so none is
// recorded.
template<class IndicesFn, class NameFn, class ViewFn>
inline bool convertPerLodObjectsAppend(std::uint16_t numLODs,
                                       std::uint16_t numObjects,
                                       IndicesFn getIndicesForLOD,
                                       NameFn getName,
                                       ViewFn getView,
                                       PidVec& assigned,
                                       const char* kind,
                                       Report& report,
                                       const pma::PolyAllocator<char>& alloc) {
    const std::uint32_t kTotalLods = numLODs + 1u;  // 32-bit: 0xFFFF + 1 does not wrap
    pma::Vector<std::int32_t> ownerLod(numObjects, -1, alloc);
    gatherLegacyLodListing(numLODs, numObjects, getIndicesForLOD, ownerLod, nullptr, kind, report);
    pma::Vector<n2io::LengthType> perLodLen(kTotalLods, 0, alloc);
    for (std::uint32_t L = 0; L < kTotalLods; ++L) {
        // Query through the read-only handle: a read-write one would create the unit.
        perLodLen[L] = asConst(getView(static_cast<std::uint16_t>(L))).ids().length();
    }
    assigned.assign(numObjects, n2io::PersistentId{});
    for (std::uint16_t g = 0; g < numObjects; ++g) {
        const auto L = static_cast<std::uint16_t>(ownerLod[g]);
        auto view = getView(L);
        const n2io::LengthType slot = perLodLen[L];
        auto ids = view.ids();
        if (!ids.resize(slot + 1u)) {
            return false;
        }
        auto names = view.names();
        if (!names.resize(slot + 1u)) {
            return false;
        }
        if (!writeStringToBuffer(names[slot], getName(g))) {
            return false;
        }
        // Refetch after the name resize: it can relocate the unit.
        assigned[g] = getView(L).ids()[slot];
        perLodLen[L] = slot + 1u;
    }
    return true;
}

// Resolve-or-assign for objects whose owner LOD is already resolved
// (import-as-merge): existing entries pair by name first, leftovers by
// ordinal (matchByName), or by pure k-th-occurrence position (nameless
// flavours); unpaired indices are assigned at their owner LOD, an index
// beyond the end of `ownerLod` at LOD 0. Hands back this format's g -> pid
// enumeration; false when a grow refuses.
template<class NameFn, class ViewFn, class ConstViewFn>
inline bool upsertPerLodObjectsByOwner(const dna3::Fragment& fragment,
                                       n2io::ObjectType objectType,
                                       std::uint16_t numLODs,
                                       std::uint16_t numObjects,
                                       const pma::Vector<std::uint16_t>& ownerLod,
                                       NameFn getName,
                                       ViewFn getView,
                                       ConstViewFn getConstView,
                                       bool matchByName,
                                       PidVec& resolved,
                                       const pma::PolyAllocator<char>& alloc) {
    const std::uint32_t kTotalLods = numLODs + 1u;  // 32-bit: 0xFFFF + 1 does not wrap
    resolved.assign(numObjects, n2io::PersistentId{});
    if (matchByName) {
        resolved = resolveExistingPids(fragment, Format::DNA, objectType, getConstView, numObjects, getName, alloc);
    } else {
        const auto byOrdinal = numberedPids(fragment, Format::DNA, objectType, alloc);
        for (std::uint16_t g = 0; g < numObjects && g < byOrdinal.size(); ++g) {
            resolved[g] = byOrdinal[g];
        }
    }
    pma::Vector<n2io::LengthType> perLodLen(kTotalLods, 0, alloc);
    for (std::uint32_t L = 0; L < kTotalLods; ++L) {
        perLodLen[L] = getConstView(L).ids().length();
    }
    for (std::uint16_t g = 0; g < numObjects; ++g) {
        if (!(resolved[g] == n2io::PersistentId{})) {
            continue;
        }
        const std::uint16_t L = (g < ownerLod.size()) ? ownerLod[g] : static_cast<std::uint16_t>(0u);
        const n2io::LengthType slot = perLodLen[L];
        auto view = getView(L);
        {
            auto ids = view.ids();
            if (!ids.resize(slot + 1u)) {
                return false;
            }
        }
        {
            auto names = view.names();
            if (!names.resize(slot + 1u)) {
                return false;
            }
            if (!writeStringToBuffer(names[slot], getName(g))) {
                return false;
            }
        }
        resolved[g] = getConstView(static_cast<std::uint32_t>(L)).ids()[slot];
        perLodLen[L] = slot + 1u;
    }
    return true;
}

// Moves the `numElements` entries from `slot` of one per-LOD table's LOD `from` to
// the end of its LOD `to`, each whole entry with its id; false when the move
// refuses or a non-Mutable backing hands out an unbound table.
template<class ViewFn>
inline bool moveToLod(ViewFn getView, std::uint16_t from, n2io::LengthType slot, n2io::LengthType numElements, std::uint16_t to) {
    // Destination first: binding it can create the LOD's unit, which would
    // invalidate a bound source handle.
    auto dstIds = getView(to).ids();
    auto srcIds = getView(from).ids();
    return dstIds && srcIds && srcIds.move(slot, &dstIds, dstIds.length(), numElements);
}

// moveToLod of the object `pid` to `ownerLod` unless it sits there, found in
// any chunk below `span`. A null id and one no chunk holds move nothing.
template<class ViewFn, class ConstViewFn>
inline bool
placeAtOwnerLod(n2io::PersistentId pid, std::uint16_t ownerLod, n2io::UnitId span, ViewFn getView, ConstViewFn getConstView) {
    if (pid == n2io::PersistentId{}) {
        return true;
    }
    for (std::uint32_t L = 0; L < span; ++L) {
        const auto slot = getConstView(L).ids().slot(pid);
        if (slot != n2io::kInvalidSlot) {
            return L == ownerLod || moveToLod(getView, static_cast<std::uint16_t>(L), slot, 1u, ownerLod);
        }
    }
    return true;
}

// The stored blend-shape channel of each of `reader`'s, at its index, once
// dnaDefinitionToDNA3 has authored them: the same ownerLod scan as
// convertPerLodObjects, each channel read from the slot that pass wrote it
// to. The channels are the importing DNA's own entries, so every pass
// resolving a channel index of `reader` reads this list: an id's ordinal is
// the index only over a fragment that held no channel, and a name cannot
// key a channel the rig does not name.
PidVec dnaBlendShapeChannelPids(const dna::DefinitionReader& reader,
                                const dna3::Fragment& fragment,
                                const pma::PolyAllocator<char>& alloc);

// Build a PID -> DNA flat-global index map by ordinal sort (forward assignment
// assigns PIDs in DNA-g order). Walks LODs 0..numLODs (numLODs being the
// chunk that states no LOD).
template<class ViewFn>
inline pma::UnorderedMap<n2io::PersistentId, std::uint16_t> buildPidToGlobalMap(std::uint16_t numLODs,
                                                                                ViewFn viewFn,
                                                                                const pma::PolyAllocator<char>& alloc) {
    struct BEntry {
        n2io::PersistentId pid;
    };
    auto entries = impl::makeVec<BEntry>(alloc);
    for (std::uint32_t L = 0; L <= numLODs; ++L) {
        const auto v = viewFn(L);
        const auto ids = v.ids();
        for (std::uint32_t i = 0; i < ids.length(); ++i) {
            entries.push_back({ids[i]});
        }
    }
    std::sort(entries.begin(), entries.end(), [](const BEntry& a, const BEntry& b) { return a.pid.ordinal() < b.pid.ordinal(); });
    auto result = impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, std::uint16_t>>(alloc);
    result.reserve(entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const std::uint16_t index = static_cast<std::uint16_t>(i);
        result.emplace(entries[i].pid, index);
    }
    return result;
}

// PID -> runtime-buffer index in the combined control layout
// [raw | psd | ml | rbf], gathered across all LODs. Each flavor's PIDs carry
// dense ordinals 0..count-1 (== DNA control index); counts mark the range
// boundaries.
struct ControlBufferIndex {
    pma::UnorderedMap<n2io::PersistentId, std::uint16_t> pidToIdx;
    std::uint16_t numRaws;
    std::uint16_t numPSDs;
    std::uint16_t numMLs;
    std::uint16_t numRBFs;

    explicit ControlBufferIndex(const pma::PolyAllocator<char>& alloc) :
        pidToIdx{impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, std::uint16_t>>(alloc)},
        numRaws{0},
        numPSDs{0},
        numMLs{0},
        numRBFs{0} {
    }
};

ControlBufferIndex buildControlBufferIndex(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc);

// False when the source entry's record refuses.
bool dnaSourceToDNA3(const dna::HeaderReader& header,
                     const dna::DescriptorReader& descriptor,
                     dna3::Fragment& fragment,
                     const pma::PolyAllocator<char>& alloc);

// The legacy layers whose content an export states beyond what a reader of
// a file version before the layer's own infers: machine-learned behavior
// (always with its Ext convention keys); RBF behavior; its Ext pose inputs,
// outputs and pose control names (no inputs, one output - the pose's own
// control at weight 1 - and a control named as the pose is what a reader
// without the layer synthesises); a joint behavior metadata representation
// other than the default; twist and swing setups; a DescriptorExt rotation
// sequence, sign or winding other than the default. The layer exports mark
// what they write and dna3HeaderToDNA raises a recorded file version below
// a marked layer's own, so no layer the export wrote is omitted.
struct DNALayersWritten {
    bool machineLearnedBehavior = false;
    bool rbfBehavior = false;
    bool rbfBehaviorExt = false;
    bool jointBehaviorMetadata = false;
    bool twistSwingBehavior = false;
    bool descriptorExt = false;
};

void dna3HeaderToDNA(const dna3::Fragment& fragment,
                     dna::HeaderWriter& writer,
                     const DNALayersWritten& written,
                     Report& report,
                     const pma::PolyAllocator<char>& alloc);

// Descriptor layer. Singleton on the DNA3 side. False when the descriptor
// refuses a setter (reported; the first importer's declared LOD count is
// judged before anything is written) or a metadata append.
bool dnaDescriptorToDNA3(const dna::DescriptorReader& reader,
                         dna3::Fragment& fragment,
                         bool merge,
                         const pma::PolyAllocator<char>& alloc);

// Definition layer: names + per-LOD indices for joints, controls, blend
// shapes, animated maps, meshes. DNA keeps objects global with per-LOD
// index lists; DNA3 stores each object ONCE at the COARSEST LOD listing it,
// a listing that is not that placement's activity kept as the object's
// DNA LOD set. No name may appear
// at two LODs (DNATest.LODNameUniquenessInvariant). On a merge the
// first importer's joints and meshes are paired, not re-authored, and an
// animated map is paired onto the stored channel of the binding its name
// "<texture map>.<mask>" spells over held texture tables, else onto the
// stored map of its name; a DNA map paired with none is authored, and
// bindAnimatedMapsByName then binds the maps whose names spell a binding.
// False, reported, when a DNA mesh has no stored twin of its name, a stored
// mesh exported to the rig has no DNA twin, or a pair states another
// topology or LOD listing. A malformed per-LOD listing of the channels or
// the meshes is repaired under `report`.
bool dnaDefinitionToDNA3(const dna::Reader& reader,
                         dna3::Fragment& fragment,
                         Report& report,
                         const pma::PolyAllocator<char>& alloc);

// Owner LOD (coarsest LOD at which the control is still referenced) per
// control, per flavor, indexed by DNA control index. Unreferenced controls
// land at LOD 0 (finest; safe over-assignment).
struct ControlOwnerLods {
    pma::Vector<std::uint16_t> raw;
    pma::Vector<std::uint16_t> gui;
    pma::Vector<std::uint16_t> psd;
    pma::Vector<std::uint16_t> ml;
    pma::Vector<std::uint16_t> rbf;
    // Per ML control, 1 for one an ML network or scatter names as an output,
    // listed at a LOD or at none.
    pma::Vector<std::uint8_t> mlOutput;

    explicit ControlOwnerLods(const pma::PolyAllocator<char>& alloc) :
        raw{alloc},
        gui{alloc},
        psd{alloc},
        ml{alloc},
        rbf{alloc},
        mlOutput{alloc} {
    }
};

// Reachability pass over all behavior consumers (PSD deps to transitive
// fixpoint) to derive owner LODs; GUI owners derive from their raw outputs.
// Every branch is exact or a conservative superset - under-assignment would
// drop a control.
ControlOwnerLods computeControlOwnerLods(const dna::Reader& reader, const pma::PolyAllocator<char>& alloc);

// Per RBF control (index == DNA RBF control index), 1 when the import
// empties it: a pose output control written by MORE THAN ONE solver and
// read by no consumer of the rig loses every output edge (the control
// index and its parallel weight leave every pose's row) and is not
// authored - no pid, no name entry, no activity rows - because two solvers
// writing one control is dna3algo's RBFSolverOutputDuplicate Error and an
// output nothing reads carries no meaning. The readers judged: PSD column
// (input) indices, ML net input indices and ext Gather parameters, joint
// group / blend shape channel / animated map (conditional table) input
// indices, twist and swing input control indices, RBF solver raw and pose
// input indices (raw controls only, so never a pose control). Not readers:
// PSD rows, ML net outputs and ext Scatter parameters, pose output indices
// and gui-to-raw outputs - all writes. A control the fragment already
// carries under its name (import-as-merge) pairs instead, read or not. A
// shared output something reads stays as DNA states it (dna3algo reports
// it; the import does not refuse); a control written by one solver is never
// touched, whatever its pose is named.
pma::Vector<std::uint8_t> deadSharedPoseOutputsOf(const dna::Reader& reader,
                                                  const dna3::Fragment& fragment,
                                                  Report& report,
                                                  const pma::PolyAllocator<char>& alloc);

// A legacy ML scatter: a network (`net`, `O` its index) where the import
// builds its scatter groups from the networks, else an ext Scatter op.
// `network` is its writer: the network it is or its producer MLP reads, a
// value past the networks for an op no MLP produces. `offset` is its
// scatterConcatenationOffset (0 for a network). `producedEnd` is one
// past the last position of the producer's output vector its network
// writes (no bound for a network or an op no MLP produces): the import's
// one lookup of an ext op's producer.
struct LegacyMLScatter {
    std::uint16_t T;
    std::uint16_t S;
    std::uint16_t O;
    bool net;
    std::uint32_t network;
    std::uint32_t offset;
    std::size_t producedEnd;
};

// The scatter writing a runtime-buffer index first (1 + its index in the
// roles' `scatters`; 0: none) and that output's position in it.
struct LegacyMLScatterOutput {
    std::uint32_t scatter;
    std::uint32_t position;
};

// The elements of a flat table of `rows` rows over LODs 0 to `numLODs`
// (LOD `numLODs`: the chunk that states no LOD), counted in 64 bits, which
// the length of a list held in memory times at most 0x10000 does not
// outgrow. Under poolOffsetHolds, an index of a row and LOD, an entry
// index (an entry is a row) and the kept-entry states stay below the
// 32-bit sentinels the import keeps beside them (kNoMLJointsEntry,
// kActive, kInactive).
inline std::uint64_t lodTableLengthOf(std::size_t rows, std::uint16_t numLODs) {
    return std::uint64_t{rows} * (std::uint64_t{numLODs} + 1u);
}

// Which legacy ML controls a scatter writes, an ML joints entry pairs with a
// joint in range, and a consumer outside the ML layer names (the runtime
// buffer is [raw | psd | ml | rbf]; `writerOfRt` spans all of it, the other
// two index the ml range). An ext Scatter op
// writing an index is its scatter ahead of a network; a scatter writes the
// parameters its network produces alone.
//
// `outputsAt`, per scatter and LOD (scatter x numLODs + LOD), is how many
// of its outputs the legacy computes there: an ext op's MLP row prefix
// from its offset, a network's every output, 0 where it is not listed or
// the import builds no group of it. An ML joints entry (output a joint in
// range, input one a scatter writes) is computed at L where its joint is
// resident and its position lies under that count. `activity`, per entry
// and LOD (entry x numLODs + LOD), is kActive, kInactive, or the entry
// kept in its stead, decided per joint component (translation, rotation or
// scale) and LOD from that component's entries there alone: a translation
// or scale keeps its first computed entry's writer, a rotation the writer
// of its first entry whose joint is resident - the one the legacy
// evaluator reads, computed there or not; of that writer every computed
// entry is active but a repeat of an attribute, and every other computed
// entry is dropped there. `unstorable` names the first component the
// import cannot store, which it refuses (mlUnstorableComponentGate). Both
// tables are sized at the reader's LOD count where a 32-bit offset
// addresses them (lodTableLengthOf), else at none: `numLODs` holds 0, no
// entry is active or dropped, and the import refuses
// (mlLodTablesWidthGate). The import computes the roles once and hands
// them to its gates and passes.
struct LegacyMLControlRoles {
    enum : std::uint32_t {
        kActive = 0xFFFFFFFFu,
        kInactive = 0xFFFFFFFEu
    };

    // A component whose writer's rows would not share one LOD set, the one
    // entry DNA3 stores it as per chunk. RowPrefixCut: at `lod`, a LOD the
    // component's joint is resident at, the row prefix of the scatter kept
    // there covers entry `first` and no entry of `second`'s attribute
    // (another scatter cuts nothing). RepeatShifting:
    // entries `first` and `second` of one scatter name one (joint,
    // attribute), `first` active at `earlierLod` and `second` at `lod`.
    struct Unstorable {
        enum class Kind : std::uint8_t {
            None,
            RowPrefixCut,
            RepeatShifting
        };
        Kind kind;
        std::uint32_t first;
        std::uint32_t second;
        std::uint16_t earlierLod;
        std::uint16_t lod;
    };

    pma::Vector<LegacyMLScatter> scatters;
    pma::Vector<LegacyMLScatterOutput> writerOfRt;
    pma::Vector<std::uint8_t> paired;
    pma::Vector<std::uint8_t> referenced;
    pma::Vector<std::size_t> outputsAt;
    pma::Vector<std::uint32_t> activity;
    std::uint16_t numLODs;
    Unstorable unstorable;

    explicit LegacyMLControlRoles(const pma::PolyAllocator<char>& alloc) :
        scatters{alloc},
        writerOfRt{alloc},
        paired{alloc},
        referenced{alloc},
        outputsAt{alloc},
        activity{alloc},
        numLODs{0u},
        unstorable{Unstorable::Kind::None, 0u, 0u, 0u, 0u} {
    }

    bool writes(std::size_t rt) const {
        return rt < writerOfRt.size() && writerOfRt[rt].scatter != 0u;
    }

    const LegacyMLScatter& writerOf(std::size_t rt) const {
        return scatters[writerOfRt[rt].scatter - 1u];
    }

    std::uint32_t activityOf(std::size_t entry, std::uint16_t lod) const {
        return activity[entry * numLODs + lod];
    }

    // Active at no LOD and dropped at one: the import pairs no control
    // with it and the export lists it no more.
    bool dropped(std::size_t entry) const {
        bool droppedSomewhere = false;
        for (std::uint16_t L = 0; L < numLODs; ++L) {
            const std::uint32_t state = activityOf(entry, L);
            if (state == kActive) {
                return false;
            }
            droppedSomewhere = droppedSomewhere || state != kInactive;
        }
        return droppedSomewhere;
    }
};

LegacyMLControlRoles legacyMLControlRolesOf(const dna::Reader& reader, const pma::PolyAllocator<char>& alloc);

// Assign every control identity exactly once at its owner LOD, in DNA
// control-index order so `pid.ordinal() == index`. Must run after
// dnaDefinitionToDNA3 and before any pass that resolves control indices to PIDs.
// A control deadSharedPoseOutputsOf empties takes no slot in the tables and
// a null slot in the DNA RBF control list, so the slots after it keep
// their DNA index while the behavior passes resolve through it. An ML
// control an ML network writes sits at its owner LOD whichever importer assigned
// it, a paired one moved there: the ML pass and the placement pass read
// such a control's chunk as the record of its network's row prefix, which
// the chunk another importer left it in is not. False, reported, when
// recording an enumeration or such a move refuses.
bool dnaControlIdentitiesToDNA3(const dna::Reader& reader,
                                const LegacyMLControlRoles& roles,
                                const ControlOwnerLods& owners,
                                const pma::Vector<std::uint8_t>& deadPoseOutputs,
                                dna3::Fragment& fragment,
                                const pma::PolyAllocator<char>& alloc);

// Behavior layer: GUI-to-Raw, PSDs, joint groups, blend shape and animated
// map behavior, populated schema-natively into their units. False,
// reported, when a merge pairs the GUI-to-raw mapping or a PSD net onto a
// stored one that states other entries, inputs or multipliers, the PSD
// rows and the stored nets do not pair off completely, or a grow refused.
// A (control, map) pair's animated map rows are DNA's band, one row per
// [from, to] interval, replacing the stored rows of the pair; the pairs
// DNA alone states join at their map's unit, and the units' rows take
// mergeAnimatedMapRowOrder's order. The export writes the rows per map in
// DNA order, stable within a map.
// A blend-shape channel's rows state its one driver, held in the channel's
// cell whichever LOD prefix lists them: the control of the last row naming
// the channel, as the legacy evaluator applies the rows in order, and none
// for a stored channel no row names, whatever its cell held - a driver the
// views wrote or one of an image loaded without its format orders. Rows
// ahead of it naming another control are one Repair entry of the channel,
// channels active at LODs their rows stop short of another; rows stating
// the driver once more and rows naming a channel or a control the DNA does
// not hold are one Loss entry each. The export writes one row per driven
// channel, the units lowest-detail first and a unit's channels in slot
// order.
bool dnaBehaviorToDNA3(const dna::BehaviorReader& reader,
                       const dna::DefinitionReader& defReader,
                       dna3::Fragment& fragment,
                       std::uint16_t numLODs,
                       Report& report,
                       const pma::PolyAllocator<char>& alloc);

// A Descriptor's Euler conventions as stored; the unit's Invalid reads as
// degrees. tdm scales each angle by its sign, so an unauthored sign reads
// every record as the identity: the exports judge the signs first, through
// descriptorConventionUnknown.
struct RotationConventions {
    dna3::RotationMeasure unit;
    tdm::rot_seq sequence;
    tdm::rot_sign signs;

    RotationConventions() :
        unit{dna3::RotationMeasure::Invalid},
        sequence{},
        signs{} {
    }
    RotationConventions(dna3::RotationMeasure unit_, tdm::rot_seq sequence_, tdm::rot_sign signs_) :
        unit{unit_},
        sequence{sequence_},
        signs{signs_} {
    }
};
RotationConventions rotationConventionsOf(const dna3::Fragment& fragment);

// The descriptor's conventions as stored, for the export gate.
DescriptorConventions descriptorConventionsOf(const dna3::Fragment& fragment);

// An angle in radians in the rig's rotation measure.
double inRotationMeasure(double radians, dna3::RotationMeasure unit);

// Euler <-> quaternion (XYZW) under the conventions: a zero triple is the
// identity quaternion; a record with no direction - the all-zero record, the
// identity spelling of a sparse delta column, or one with a non-finite
// component - is the zero triple, and every other record is the rotation of
// its direction, scaled by its largest component before normalizing so a
// subnormal-scale or overflowing record reads as its unit-range twin does.
// Both evaluate in double and narrow once: the C runtimes' float sin, cos,
// asin and atan2 differ in the last place, so a float evaluation converts a
// rig to other bytes on another platform. Their double forms are not
// correctly rounded either; a narrowed value still differs with a chance
// near 2^-29. An Euler angle reaches radians in float, as the legacy
// evaluator takes it - one multiply, the same on every platform - so 180
// degrees stays a float pi above pi and its quaternion's w keeps the sign
// the runtime blends a half-turn delta by.
tdm::fvec4 quaternionOfEuler(const tdm::fvec3& euler, const RotationConventions& conventions);
tdm::fvec3 eulerOfQuaternion(const tdm::fvec4& quaternion, const RotationConventions& conventions);
bool isZeroRecord(const tdm::fvec4& record);

// A delta record as the Euler triple the runtime blends like the record:
// a delta is weighted from identity on the w >= 0 form of its own
// quaternion, so a half turn (w ~ 0) spelled +180 and -180 is two deltas
// that blend to opposite quarter turns, while the decode reads both as one
// rotation. The decode keeps its spelling when its re-encoding reproduces
// the record on that hemisphere; otherwise one angle is wound a turn, which
// negates the re-encoding - toward zero first, then away, the angles by
// descending magnitude, so a half turn's own angle flips before a small one
// winds to a full turn - and the first spelling that reproduces it is
// taken. A half turn about a compound axis has every winding's w within
// rounding of zero as well, so when none reproduces the record one angle is
// moved by one to 256 ulps, doubling, the smallest move that does taken.
// The record is judged as the rotation of its direction at any scale, the
// hemisphere test being scale-invariant; the all-zero record is the
// identity spelling, true. False, `euler` the decode, when no spelling
// reproduces it; false, `euler` the zero triple, for a record with a
// non-finite component, which has no direction.
bool deltaEulerOfQuaternion(const tdm::fvec4& quaternion, const RotationConventions& conventions, tdm::fvec3& euler);

// A quaternion-flagged joint's EulerX/Y/Z delta rows, in every chunk, become its
// QuaternionX..W rows: per column the unit quaternion of the Euler delta, a
// zero column staying all-zero. False when reshaping a block refused;
// `reencodedRows` counts the Euler rows re-encoded up to and including that
// block.
bool quaternionizeDeltaRows(dna3::Fragment& fragment,
                            const impl::PidIndexMap& quaternionJoints,
                            const RotationConventions& conventions,
                            std::size_t& reencodedRows,
                            const pma::PolyAllocator<char>& alloc);

// The canonical tag records a legacy import writes: TranslationX..Z, and
// for a rotation EulerX/Y/Z with the fourth slot unused or QuaternionX..W.
dna3::JointAttribute3 canonicalTranslationTags();
dna3::JointAttribute4 rotationTags(bool quaternion);
// A rotation record is a quaternion when any of its tags is a quaternion
// component (an Invalid tag reads as the slot's Euler default).
bool quaternionRotationTags(const dna3::JointAttribute4& tags);
// The components of a tagged record in family order, each read from the
// slot its tag names (an Invalid tag reads as the slot's canonical
// component): a translation / scale triple, a Euler triple (the record's
// unused slot ignored), a quaternion XYZW.
tdm::fvec3 vectorOfTaggedRecord(const tdm::fvec3& values, const dna3::JointAttribute3& tags, dna3::JointAttribute familyX);
tdm::fvec3 eulerOfTaggedRecord(const tdm::fvec4& values, const dna3::JointAttribute4& tags);
tdm::fvec4 quaternionOfTaggedRecord(const tdm::fvec4& values, const dna3::JointAttribute4& tags);

// DNA <-> DNA3 enum translation, by enumerator name. DNA3 reserves
// 0 = Invalid as a sentinel; DNA's enums start at 0 with no such sentinel,
// so Invalid exports as the first legacy enumerator. The legacy rotation
// flag is the family a stored rotation record's tags name.
dna::RotationRepresentation rotationRepFromDNA3(const dna3::JointAttribute4& tags);
dna3::TwistAxis twistAxisToDNA3(dna::TwistAxis v);
dna::TwistAxis twistAxisFromDNA3(dna3::TwistAxis v);
const char* blendFormName(dna3::BlendType form);
dna3::RBFSolverType rbfSolverTypeToDNA3(dna::RBFSolverType v);
dna::RBFSolverType rbfSolverTypeFromDNA3(dna3::RBFSolverType v);
dna3::RBFDistanceMethod rbfDistanceMethodToDNA3(dna::RBFDistanceMethod v);
dna::RBFDistanceMethod rbfDistanceMethodFromDNA3(dna3::RBFDistanceMethod v);
dna3::RBFFunctionType rbfFunctionTypeToDNA3(dna::RBFFunctionType v);
dna::RBFFunctionType rbfFunctionTypeFromDNA3(dna3::RBFFunctionType v);
dna3::RBFNormalizeMethod rbfNormalizeMethodToDNA3(dna::RBFNormalizeMethod v);
dna::RBFNormalizeMethod rbfNormalizeMethodFromDNA3(dna3::RBFNormalizeMethod v);
dna3::AutomaticRadiusMode automaticRadiusToDNA3(dna::AutomaticRadius v);
dna::AutomaticRadius automaticRadiusFromDNA3(dna3::AutomaticRadiusMode v);

// JointBehaviorMetadata: DNA stores a flat global-index array; DNA3 carries
// the rotation flag as the joints' `neutralRotationAttributes` record (the
// Euler tags for a Euler flag - the import states what the rig says,
// Invalid being the unauthored state). Translated via a name -> globalIdx
// map. A Quaternion-flagged joint's neutral rotation and Euler delta rows
// are re-encoded as quaternions, the re-encoding one Loss entry. False when
// a tag column or a delta block refused its reshape.
bool dnaJointBehaviorMetadataToDNA3(const dna::JointBehaviorMetadataReader& reader,
                                    const dna::DefinitionReader& defReader,
                                    dna3::Fragment& fragment,
                                    Report& report,
                                    const pma::PolyAllocator<char>& alloc);

// Reverse: a joint's representations at its slot of DNA's joint list.
void dna3JointBehaviorMetadataToDNA(const dna3::Fragment& fragment,
                                    dna::JointBehaviorMetadataWriter& writer,
                                    DNALayersWritten& written,
                                    const pma::PolyAllocator<char>& alloc);

// TwistSwingBehavior: the legacy tables have no LOD axis. An imported setup
// is placed by its outputs: one entry per span of consecutive outputs whose
// joints own one chunk (the coarsest LOD at which a joint is active), in
// output order, the format's setup order recorded; the export walks the
// recorded order and re-joins the pieces of one setup. The DNA import
// writes each legacy weight as both signs, derives a twist's form from
// swing-quad sharing and writes every swing as CounterRotation, the form
// legacy RigLogic applies to every swing; the DNA export refuses a weight
// that differs per sign and drops the form, a Loss entry when it is not the
// one legacy applies (a twist: the re-derived one; a swing: CounterRotation).

struct TwistSwingEntry {
    std::uint32_t chunk;
    n2io::LengthType index;
};

// One legacy setup as the fragment holds it: its entries in assignment
// order, and the head the order read names for it - its first entry's id,
// an id the fragment does not hold, or the null id where it names none.
struct LegacySetup {
    pma::Vector<TwistSwingEntry> pieces;
    n2io::PersistentId head;
};

// RDF carries no blend weights, a column the data cannot do without: the
// import authors the neutral weight, 1.0 per output joint, through the
// output anchor; the export drops the column (RDF cannot store it) and
// reports a Loss only for a weight other than this one.
constexpr float kRDFBlendWeight = 1.0f;

// The values an import writes into a column its format does not hold, read
// by the import that writes them and by the other format's export, which
// counts a record of that column under UnitsUnheld only where it differs.
// DNA holds no neutral joint scale: its import writes the identity scale
// and its tags.
constexpr float kRestoredNeutralScale[3] = {1.0f, 1.0f, 1.0f};
constexpr dna3::JointAttribute kRestoredNeutralScaleAttributes[3] = {dna3::JointAttribute::ScaleX,
                                                                     dna3::JointAttribute::ScaleY,
                                                                     dna3::JointAttribute::ScaleZ};

inline tdm::fvec3 restoredNeutralScale() {
    return tdm::fvec3{kRestoredNeutralScale[0], kRestoredNeutralScale[1], kRestoredNeutralScale[2]};
}

inline dna3::JointAttribute3 restoredNeutralScaleAttributes() {
    return dna3::JointAttribute3{kRestoredNeutralScaleAttributes[0],
                                 kRestoredNeutralScaleAttributes[1],
                                 kRestoredNeutralScaleAttributes[2]};
}
// DNA names its one UV channel nothing: its import names the set "uv0",
// the one the legacy formats imply.
constexpr char kRestoredUVSetName[] = "uv0";
constexpr std::size_t kRestoredUVSetNameLength = sizeof(kRestoredUVSetName) - 1u;

template<class TText>
inline bool isRestoredUVSetName(const TText& name) {
    return name.length() == kRestoredUVSetNameLength &&
           std::memcmp(name.data(), kRestoredUVSetName, kRestoredUVSetNameLength) == 0;
}

// The one of a mesh's `numSets` UV sets the DNA export writes: the first
// `isUV0` takes for the set named kRestoredUVSetName, else the first.
template<class TIsUV0>
std::uint32_t writtenUVSetOf(std::uint32_t numSets, TIsUV0 isUV0) {
    for (std::uint32_t s = 0u; s < numSets; ++s) {
        if (isUV0(s)) {
            return s;
        }
    }
    return 0u;
}
// DNA holds no default value of an ML control scatter's output.
constexpr float kRestoredScatterDefaultValue = 0.0f;
// RDF holds no RBF pose scale and no output control weight: the neutral
// multiplier.
constexpr float kRestoredRBFPoseScale = 1.0f;
constexpr float kRestoredRBFOutputControlWeight = 1.0f;
// RDF holds no file generation, file version or database max LOD of its
// source entry.
constexpr std::uint16_t kRestoredRDFSourceField = 0u;
// The graph a DNA without the machine learned extension imports into.
constexpr char kRestoredLegacyGraphName[] = "legacy";
constexpr std::size_t kRestoredGraphNameCapacity = 24u;

// The name the DNA import gives the graph of ML type `type` of a DNA's
// machine learned extension, written into `name`; its length.
inline std::size_t restoredGraphName(std::uint16_t type, char (&name)[kRestoredGraphNameCapacity]) {
    const int written = std::snprintf(name, sizeof(name), "graph_%u", type);
    return written > 0 ? static_cast<std::size_t>(written) : 0u;
}

// The ML type the DNA export gives the graph at `slot` of `ids`, the
// fragment's graphs: the number of graphs whose whole id precedes its own,
// its rank in the export's sort of them.
inline std::size_t mlTypeOf(n2io::Buffer<const n2io::PersistentId> ids, n2io::LengthType slot) {
    std::size_t type = 0u;
    for (n2io::LengthType i = 0u; i < ids.length(); ++i) {
        type += impl::pidBefore(ids[i], ids[slot]) ? 1u : 0u;
    }
    return type;
}

// The name the RDF import gives an animated map it authors,
// "<texture map>.<texture mask>", handed to `append` piece by piece.
template<class TText, class TAppend>
void restoredAnimatedMapName(const TText& textureMap, const TText& mask, TAppend&& append) {
    append(textureMap.data(), static_cast<std::size_t>(textureMap.length()));
    append(".", std::size_t{1u});
    append(mask.data(), static_cast<std::size_t>(mask.length()));
}

// The chunk holding `joint` - the coarsest LOD at which it is active (the
// chunk that states no LOD when it is active nowhere); `unitIdSpan()` when it does not
// resolve.
std::uint32_t jointChunk(const dna3::Fragment& fragment, const n2io::PersistentId& joint);

// Append one entry at `chunk`; `id` takes its id. False, reported, when a
// grow refuses (an exhausted ordinal counter, an engine refusal): the entry
// is then partly authored and the caller restores its capture.
bool authorTwist(dna3::Fragment& fragment,
                 std::uint32_t chunk,
                 const char* name,
                 std::size_t nameLength,
                 dna3::TwistAxis axis,
                 const PidVec& inputs,
                 const PidVec& outputs,
                 const pma::Vector<dna3::TwistWeight>& weights,
                 dna3::BlendType form,
                 n2io::PersistentId& id);
bool authorSwing(dna3::Fragment& fragment,
                 std::uint32_t chunk,
                 const char* name,
                 std::size_t nameLength,
                 dna3::TwistAxis axis,
                 const PidVec& inputs,
                 const PidVec& outputs,
                 const pma::Vector<float>& weights,
                 dna3::BlendType form,
                 n2io::PersistentId& id);

// The joints of the fragment's twists and swings `format`'s export leaves
// out: an output of unnumberedObjects, an input whose rotation spelling
// (rebuildJointRotationControlIndices) names a raw control of it.
struct UnnumberedSetupJoints {
    impl::PidIndexMap inputs;
    impl::PidIndexMap outputs;
};
UnnumberedSetupJoints unnumberedSetupJoints(const dna3::Fragment& fragment, Format format, const pma::PolyAllocator<char>& alloc);

// Place one legacy setup: one entry per span of consecutive outputs whose
// joints own one chunk (an output that does not resolve goes with chunk 0),
// in output order, so the pieces re-joined in assignment order restore the
// source's output order exactly; the first entry's id - the setup's head -
// is appended to `order`. The weights are parallel to the outputs. A null
// input or output (a joint the rig does not carry) is dropped under `report`,
// an output with its weight. False when authoring an entry refuses.
// Where the rig held setups of the type before the import (`stored`, as
// legacyTwistSetups / legacySwingSetups gave them) none is authored: the
// setup - of index `order.size()` - pairs with the stored one of that
// index and must state its form, inputs and outputs, and an axis other
// than Invalid and the weights where the format states them
// (`weightsStated`: DNA does; RDF, handing the neutral ones, does not),
// which a setup stating neither takes, must be the stored setup's where it
// states them; false, reported as `importer`'s refusal of the `format`
// file, naming the first that differs. The stored setup states its weights
// where it holds one that is not kRDFBlendWeight, or holds one and `stored`
// names no head for it: past singleImportGate the order `stored` was read
// under is the other format's, so a DNA's merge finds the heads an RDF
// import recorded, whose weights of kRDFBlendWeight state none. A stored
// joint of `unnumbered` is no member of the file: neither compared nor
// restated, an output keeping its weight. The stored setup's first entry
// is appended to `order`.
bool placeTwist(const char* importer,
                const char* format,
                dna3::Fragment& fragment,
                const pma::Vector<LegacySetup>& stored,
                const UnnumberedSetupJoints& unnumbered,
                const char* name,
                std::size_t nameLength,
                dna3::TwistAxis axis,
                const PidVec& inputs,
                const PidVec& outputs,
                const pma::Vector<dna3::TwistWeight>& weights,
                bool weightsStated,
                dna3::BlendType form,
                PidVec& order,
                Report& report,
                const pma::PolyAllocator<char>& alloc);
bool placeSwing(const char* importer,
                const char* format,
                dna3::Fragment& fragment,
                const pma::Vector<LegacySetup>& stored,
                const UnnumberedSetupJoints& unnumbered,
                const char* name,
                std::size_t nameLength,
                dna3::TwistAxis axis,
                const PidVec& inputs,
                const PidVec& outputs,
                const pma::Vector<float>& weights,
                bool weightsStated,
                dna3::BlendType form,
                PidVec& order,
                Report& report,
                const pma::PolyAllocator<char>& alloc);

// What an entry short of a column a setup is told by - its axis, form,
// name or inputs - is to the grouping of entries into setups. `NoEntry`:
// the column holds no entry there, an export's read, so the entry is the
// setup its other columns tell. `ComparedSetup`: the entry is a piece of
// the setup it is compared with, so a merge's pairing meets it in that
// setup and refuses it by name.
enum class ShortSetupKey {
    NoEntry,
    ComparedSetup
};

// Every entry as the legacy setups `format` sees, under the order read:
// `format`'s, or, when `format` recorded none, the other format's - the
// importer that authored the setups recorded their heads. Each id of that
// order the fragment holds heads one setup. An unrecorded entry starts a
// setup under the id of the order assigned last before it among those the
// fragment does not hold (a nulled slot is no head), where the fragment
// holds no entry assigned between the two: the first piece a load filtered
// past a head's chunk leaves of a setup. Any other unrecorded entry is the
// next piece of the setup of the entry assigned last before it, where that
// setup has a head and the entry its name, axis and inputs (and form) -
// what was assigned between the two and is not held is the pieces a
// filtered load left out - and a setup of its own with no head otherwise
// (a twist the rewrite pass authored). No stored mark tells a piece from
// an entry authored later: one authored behind a head the fragment does
// not hold, or with the key of a setup that has a head behind that setup,
// nothing held between, reads as the piece. Setups come in the order of
// their heads in the order read, those with no head after them in
// assignment order, outputs piece by piece - the source's order, as the
// pieces are its spans.
pma::Vector<LegacySetup> legacyTwistSetups(const dna3::Fragment& fragment,
                                           Format format,
                                           ShortSetupKey shortKey,
                                           const pma::PolyAllocator<char>& alloc);
pma::Vector<LegacySetup> legacySwingSetups(const dna3::Fragment& fragment,
                                           Format format,
                                           ShortSetupKey shortKey,
                                           const pma::PolyAllocator<char>& alloc);

// The merge of the `label` file, of format `format`, stating `numTwists`
// twist and `numSwings` swing setups, judged before any write: once the rig
// holds a setup and the file states one, of either type, the setups of each
// type pair in order, so the rig must hold as many of each as the file
// states. False, reported as `importer`'s refusal, naming the type.
bool twistSwingPairingGate(const char* importer,
                           const char* label,
                           const dna3::Fragment& fragment,
                           Format format,
                           std::uint16_t numTwists,
                           std::uint16_t numSwings,
                           const pma::PolyAllocator<char>& alloc);

// Recover the driving joint name from a rotation-channel control name
// (`<joint>.<component>`: x/y/z Euler, x/y/z/w or qx/qy/qz/qw quaternion);
// returns empty when there is no '.' separator.
impl::String jointNameFromControlName(const char* data, std::size_t len, const pma::PolyAllocator<char>& alloc);

// Rotation-channel control-name suffixes. Reverse matching checks quaternion first;
// quaternion wins so a joint carrying both never double-emits.
std::array<const char*, 4> rotationChannelSuffixesQuat();
std::array<const char*, 4> rotationChannelSuffixesEuler();

// Legacy channel suffixes beside the rotation ones: translation, the
// `.rx/.ry/.rz` rotation spelling, scale.
std::array<const char*, 3> translationChannelSuffixes();
std::array<const char*, 3> rotationChannelSuffixesEulerNamed();
std::array<const char*, 3> scaleChannelSuffixes();

// The joint attribute a control's channel suffix names, read on its own -
// `.tx/.ty/.tz`, `.rx/.ry/.rz` or `.x/.y/.z` (EulerX..Z), `.qx/.qy/.qz/.qw`
// (QuaternionX..W), `.w` (QuaternionW), `.sx/.sy/.sz`; Invalid for any other
// name. A bare `.x/.y/.z/.w` quartet is one quaternion: the driver-row
// collection reads a joint's rotation channels as one family, so its `.w`
// moves the `.x/.y/.z` rows into the quaternion family.
dna3::JointAttribute jointAttributeOfControlName(const char* data, std::size_t len);

// What a legacy raw control drives, from its name: the joint of a
// `<joint>.<channel>` control (null for any other control) and the attribute
// its suffix names (Invalid for none).
struct ControlDriver {
    n2io::PersistentId joint;
    dna3::JointAttribute attribute;

    ControlDriver() :
        joint{},
        attribute{dna3::JointAttribute::Invalid} {
    }
    ControlDriver(const n2io::PersistentId& joint_, dna3::JointAttribute attribute_) :
        joint{joint_},
        attribute{attribute_} {
    }
};

// A family's tags are consecutive from its X tag: component `c` of the
// family, membership within `span` components, and a member's component.
// Both directions guard the `span` bound (asserted - every caller tests
// `inFamily` first, so a trip is a defect): the families sit back to back,
// so an over-range component would name another family's tag and a foreign
// member's component would wrap past any record.
inline dna3::JointAttribute componentAttribute(dna3::JointAttribute familyX, std::uint32_t component, std::uint32_t span) {
    assert(component < span);
    (void)span;
    return static_cast<dna3::JointAttribute>(static_cast<std::uint32_t>(familyX) + component);
}
inline bool inFamily(dna3::JointAttribute attribute, dna3::JointAttribute familyX, std::uint32_t span) {
    const auto value = static_cast<std::uint32_t>(attribute);
    return value >= static_cast<std::uint32_t>(familyX) && value < static_cast<std::uint32_t>(familyX) + span;
}
inline std::uint32_t componentOf(dna3::JointAttribute attribute, dna3::JointAttribute familyX, std::uint32_t span) {
    assert(inFamily(attribute, familyX, span));
    (void)span;
    return static_cast<std::uint32_t>(attribute) - static_cast<std::uint32_t>(familyX);
}

// Legacy DNA numbers raw controls in the recorded DNA enumeration (ordinal
// fallback) and spells every paired entity as DNA's format names records
// it, canonical otherwise; `names[i]` is legacy raw control i's spelling.
struct LegacyRawControls {
    PidVec pids;
    pma::Vector<impl::String> names;
};
LegacyRawControls legacyRawControls(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc);

// legacy raw-control name -> legacy raw-control index.
impl::Map<impl::String, std::uint16_t, impl::StringHash> legacyRawControlIndexOf(const LegacyRawControls& controls,
                                                                                 const pma::PolyAllocator<char>& alloc);

// The legacy spelling of every raw control of unnumberedObjects.
impl::Set<impl::String, impl::StringHash> unnumberedRawControlNames(const dna3::Fragment& fragment,
                                                                    const pma::PolyAllocator<char>& alloc);

// joint id -> the joint's legacy spelling, over the joint tables of every
// chunk below chunkSpanOf: an entry per id inside its table's names column.
pma::UnorderedMap<n2io::PersistentId, impl::String> legacyJointNames(const dna3::Fragment& fragment,
                                                                     const pma::PolyAllocator<char>& alloc);

// The drivers of a legacy raw-control name table: `names[i]` is legacy raw
// control i's spelling, `jointPidOfName` the joint each `<joint>` spelling
// resolves to.
pma::Vector<ControlDriver> controlDriversOf(const pma::Vector<impl::String>& names,
                                            const impl::Map<impl::String, n2io::PersistentId, impl::StringHash>& jointPidOfName,
                                            const pma::PolyAllocator<char>& alloc);

// controlDriversOf over the fragment's legacy raw-control and joint
// spellings.
pma::Vector<ControlDriver> buildControlDrivers(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc);

// Rebuild a DNA rotation-channel raw-control-index list from a group's
// driving joint PIDs: per joint the first spelling the rig carries
// completely - the quaternion `.q*` quartet, the bare `.x/.y/.z` triple
// (with its `.w` when present), the `.rx/.ry/.rz` triple - else the first
// spelling with any channel, so a stray channel of an earlier spelling never
// hides the complete one; control indices collected in channel order. A
// spelling is chosen over the controls the rig holds: a joint whose chosen
// spelling names one of `unnumbered` (controls the export does not number)
// adds no index and its position in the row to `*dropped`.
template<class JointRow>
inline pma::Vector<std::uint16_t>
rebuildJointRotationControlIndices(const JointRow& jointRow,
                                   const pma::UnorderedMap<n2io::PersistentId, impl::String>& jointNames,
                                   const impl::Map<impl::String, std::uint16_t, impl::StringHash>& controlNameToIdx,
                                   const impl::Set<impl::String, impl::StringHash>* unnumbered = nullptr,
                                   impl::DroppedIndices* dropped = nullptr) {
    const pma::PolyAllocator<char> alloc{jointNames.get_allocator()};
    struct Spelling {
        const char* const* suffixes;
        std::uint32_t channels;
        std::uint32_t complete;  // the leading channels a complete spelling carries
    };
    const auto quat = rotationChannelSuffixesQuat();
    const auto bare = rotationChannelSuffixesEuler();
    const auto named = rotationChannelSuffixesEulerNamed();
    const Spelling spellings[] = {{quat.data(), 4u, 4u}, {bare.data(), 4u, 3u}, {named.data(), 3u, 3u}};
    auto arr = impl::makeVec<std::uint16_t>(alloc);
    auto found = impl::makeVec<std::uint16_t>(alloc);
    auto partial = impl::makeVec<std::uint16_t>(alloc);
    std::size_t position = 0;
    for (const n2io::PersistentId& joint : jointRow) {
        const std::size_t at = position++;
        const auto nameAt = jointNames.find(joint);
        if (nameAt == jointNames.end() || nameAt->second.empty())
            continue;
        const impl::String& jn = nameAt->second;
        partial.clear();
        bool partialUnnumbered = false;
        bool complete = false;
        bool chosenUnnumbered = false;
        for (const auto& spelling : spellings) {
            found.clear();
            std::uint32_t leading = 0;
            std::uint32_t held = 0;
            bool foundUnnumbered = false;
            for (std::uint32_t c = 0; c < spelling.channels; ++c) {
                const impl::String name = jn + spelling.suffixes[c];
                const auto it = controlNameToIdx.find(name);
                if (it == controlNameToIdx.end()) {
                    if (unnumbered == nullptr || unnumbered->find(name) == unnumbered->end())
                        continue;
                    foundUnnumbered = true;
                } else {
                    found.push_back(it->second);
                }
                ++held;
                leading += c < spelling.complete ? 1u : 0u;
            }
            if (leading == spelling.complete) {
                complete = true;
                chosenUnnumbered = foundUnnumbered;
                break;
            }
            if (partial.empty() && !partialUnnumbered && held != 0u) {
                partial.assign(found.begin(), found.end());
                partialUnnumbered = foundUnnumbered;
            }
        }
        if (!complete)
            chosenUnnumbered = partialUnnumbered;
        if (chosenUnnumbered) {
            if (dropped != nullptr)
                dropped->add(at);
            continue;
        }
        if (complete)
            arr.insert(arr.end(), found.begin(), found.end());
        else
            arr.insert(arr.end(), partial.begin(), partial.end());
    }
    return arr;
}

// False, reported, when authoring a setup or recording an order refuses.
bool dnaTwistSwingBehaviorToDNA3(const dna::TwistSwingBehaviorReader& reader,
                                 const dna::DefinitionReader& defReader,
                                 dna3::Fragment& fragment,
                                 Report& report,
                                 const pma::PolyAllocator<char>& alloc);

bool dna3TwistSwingBehaviorToDNA(const dna3::Fragment& fragment,
                                 dna::TwistSwingBehaviorWriter& writer,
                                 Report& report,
                                 DNALayersWritten& written,
                                 const pma::PolyAllocator<char>& alloc);

// RBFBehavior: pose-level + solver-level data + per-LOD solver mapping.
// Reader getters with no DNA writer setter (jointOutputIndices, blendShape/
// animatedMap outputs) are recomputed at read time, so skipped on round-trip.
// Judges, before any write, whether every channel a DNA solver drives can
// be a driver row: its suffix names an attribute no earlier channel of the
// solver named on the same joint. A channel whose control names no joint
// the rig carries can be no row and is not judged itself. A solver with no
// other channel - it lists none, or each names no such joint - gives no
// driver row, and the import refuses. Incomplete rotation rows are not
// refused: channels leave by joint, so none leaves a row family incomplete,
// and the judgement is dna3algo's RBFRotationRowsIncomplete. Once every
// solver is admitted, the channels naming no joint are one Loss entry per
// solver under `report`, and they leave the import with their values.
bool rbfDriverCoverageGate(const dna::RBFBehaviorReader& reader,
                           const dna::DefinitionReader& defReader,
                           Report& report,
                           const pma::PolyAllocator<char>& alloc);

// A pose input or output naming a control the runtime buffer does not
// carry is dropped under `report`, an output with its weight. False,
// reported, when a grow refuses. `assigned` receives the id assigned to
// each pose and solver.
bool dnaRBFBehaviorToDNA3(const dna::RBFBehaviorReader& reader,
                          std::uint16_t numLODs,
                          std::uint16_t numPSDControls,
                          const pma::Vector<std::uint8_t>& deadPoseOutputs,
                          dna3::Fragment& fragment,
                          StoredRBFObjects& assigned,
                          Report& report,
                          const pma::PolyAllocator<char>& alloc);

// Merge onto a rig holding an RBF pose or solver: false, reported, unless
// the DNA states of each pose and solver what its stored object in `paired`
// states, as rbfPairingGate paired them, a pose member it drops recorded as
// a fresh import records it. The pairs then take the DNA-only columns
// (pose scales / output weights, solver hyperparameters / driver values);
// a solver first moves to the LOD DNA lists it down to (the chunk that
// states no LOD when DNA lists it nowhere), its listing kept as its DNA LOD set where
// it is not that placement's activity, and every pose to the coarsest chunk
// of the solvers listing it, as a fresh import places both: RDF lists
// neither at any LOD, and the controls a solver reads and writes follow its
// unit. A `paired` that is not that pairing is false too - a guard.
bool dnaRBFEnrichToDNA3(const dna::RBFBehaviorReader& reader,
                        std::uint16_t numLODs,
                        std::uint16_t numPSDControls,
                        const pma::Vector<std::uint8_t>& deadPoseOutputs,
                        const StoredRBFObjects& paired,
                        dna3::Fragment& fragment,
                        Report& report,
                        const pma::PolyAllocator<char>& alloc);

// False when legacy DNA cannot express a solver: an input joint without a
// legacy name, a channel of a present family without a raw control, a row
// no legacy channel carries, or a joint whose rows mix the Euler and
// quaternion rotation families.
bool dna3RBFBehaviorToDNA(const dna3::Fragment& fragment,
                          dna::RBFBehaviorWriter& writer,
                          std::uint16_t numLODs,
                          std::uint16_t finestLOD,
                          DNALayersWritten& written,
                          Report& report,
                          const pma::PolyAllocator<char>& alloc);

// PID -> DNA global mesh index (sorted ordinal position == DNA-g), skipping
// RDF-only slots so the numbering stays dense over exported meshes. Shared
// by the definition, geometry and ML exporters.
pma::UnorderedMap<n2io::PersistentId, std::uint16_t> buildDNAMeshPidToGlobal(const dna3::Fragment& fragment,
                                                                             const pma::PolyAllocator<char>& alloc);

// MachineLearnedBehavior forward (dnaMLBehaviorToDNA3). Populates per-LOD
// meshRegions, graphs and ops, each op with its configuration row (its
// network's layers, gather inputs, weighted-sum weights or scatter outputs)
// in the op's chunk; a legacy network several MLP ops name is copied per
// op. A legacy scatter output paired to a joint by an ML joints entry
// becomes a TransformScatter output (the attribute takes the rotation
// representation the legacy module type names) in the op of the coarsest LOD where
// the scatter runs and the joint is resident; a fused control -
// fusedMLControlsOf decides - is assigned no MLControl, while a
// ControlScatter twin keeps every other output. Ext is the LEGACY MIRROR
// when it is one ML type of three sets with numNets ops each and op n of
// every set is net n's own chain: Gather n has no dependency and carries
// net n's input list, MLP n depends on Gather n alone with parameters [n]
// and drives net n, Scatter n depends on MLP n alone and carries net n's
// output list, and at every LOD the three ops are active exactly where net
// n is. A mirror imports from the legacy reader (the chain is
// synthesized); anything else is decoded op by op. The export applies the
// same predicate over the DNA3 views, matching each chain by the MLP's net
// rather than by position - there the Network ops rank by id as the
// nets, net n's input / output lists are the Gather / ControlScatter ops of
// rank n by id, net n's activation is its MLP op's, and a scatter group
// stands for the chain's scatter where the
// mirror's reading (every output computed wherever the net runs) loses
// nothing - to choose between re-emitting the mirror and deriving ext sets.
dna3::MLActivationFunctionType activationFunctionToDNA3(dna::ActivationFunction v);
dna::ActivationFunction activationFunctionFromDNA3(dna3::MLActivationFunctionType v);
dna3::MLOperationType mlOperationTypeFromExt(dna::MachineLearnedBehaviorOperationType v);
dna::MachineLearnedBehaviorOperationType mlOperationTypeToExt(dna3::MLOperationType v);
// The type's enumerator name, as the ML entries of a Report spell it.
const char* mlOperationTypeName(dna3::MLOperationType v);
bool isLegacyMirror(const dna::MachineLearnedBehaviorReader& legacy,
                    const dna::MachineLearnedBehaviorExtReader& ext,
                    std::uint16_t numLODs);

// Compute the per-output JointAttribute from an output index modulo
// attribute-count, mirroring riglogic's getDefaultValues quaternion-W logic.
std::uint16_t numAttrsFromRotationType(std::uint16_t rotationType);

// The ML joints module's rotation type as the legacy evaluator reads it:
// the first JointRotationType key holding Euler angles or Quaternion, a
// value it does not recognise skipped, Euler angles when none does.
std::uint16_t mlJointsRotationTypeOf(const dna::MachineLearnedBehaviorExtReader& reader);

// Per (translationType, rotationType, scaleType) layout:
//   indices 0..(numTrans-1) = translation slots (X, Y, Z)
//   indices numTrans..(numTrans+numRots-1) = rotation slots
//   indices (numTrans+numRots)..(end) = scale slots
dna3::JointAttribute jointAttributeFromModular(std::uint16_t slot, std::uint16_t rotationType);

// A joint attribute's legacy tag ("tx" .. "sz"), empty for Invalid.
const char* legacyAttributeTag(dna3::JointAttribute attr);

// Objects' active LODs (ascending) keyed by PID; the first list stored for
// a PID stays.
struct ActivityByPid {
    impl::PidIndexMap indexOf;
    pma::Vector<pma::Vector<n2io::UnitId>> activeLods;

    explicit ActivityByPid(const pma::PolyAllocator<char>& alloc) :
        indexOf{impl::makeHashed<impl::PidIndexMap>(alloc)},
        activeLods{alloc} {
    }

    void insert(n2io::PersistentId pid, pma::Vector<n2io::UnitId> lods) {
        const std::uint32_t index = static_cast<std::uint32_t>(activeLods.size());
        if (indexOf.emplace(pid, index).second) {
            activeLods.push_back(std::move(lods));
        }
    }

    const pma::Vector<n2io::UnitId>* find(n2io::PersistentId pid) const {
        const auto it = indexOf.find(pid);
        return it == indexOf.end() ? nullptr : &activeLods[it->second];
    }
};

// Control PID -> its active LODs over the four control namespaces, the
// chunk that states no LOD included.
ActivityByPid controlActivityOver(const dna3::Fragment& fragment, std::uint16_t numLODs, const pma::PolyAllocator<char>& alloc);

namespace impl {

// The legacy writers reserve a table's exact length at each index past its
// end, so a table set first to last moves every entry at each new one; set
// last to first, it is sized by its first write. A loop stays first to last
// where its body appends to the loss report, can refuse, or takes its index
// from a running counter or a lookup, so the report and the numbering read
// in walk order, and its table is sized here first: `setLast(last)` sets the
// entry at `numEntries - 1`, `numEntries` the table's, to what a default
// entry holds or what the caller then sets there, so the table holds
// `numEntries` entries whatever the caller sets after; a number TIndex cannot
// index sets nothing. Not sized: a table indexed by LOD or of a fixed small
// set, one the writer grows amortized, one a pass before it sized, and one
// several walks write, whose length is the highest index any of them names.
template<class TIndex, class TSetLast>
inline void sizeLegacyTable(std::size_t numEntries, TSetLast&& setLast) {
    if ((numEntries != 0u) && (numEntries - 1u <= static_cast<std::size_t>(std::numeric_limits<TIndex>::max()))) {
        setLast(static_cast<TIndex>(numEntries - 1u));
    }
}

// The faces the DNA export writes of a stored geometry: its lookup columns'
// common prefix.
template<class TGeometry>
inline n2io::LengthType heldFaceCount(const TGeometry& geometry) {
    return std::min(geometry.faceOffsets().length(), geometry.faceLengths().length());
}

// The faces a stored geometry holds, last face first: `write(face, offset,
// length)` per face of the lookup columns' common prefix, `length` the
// corners of its span inside the pool - an empty face too: the DNA writer
// counts the faces its setter names. What the columns or the pool leave out
// is recorded as Loss under `mesh`, the index the export states the mesh at.
template<class TGeometry, class TWrite>
inline void forEachHeldFace(const TGeometry& geometry, unsigned mesh, Report& report, TWrite&& write) {
    const auto faceOffsets = geometry.faceOffsets();
    const auto faceLengths = geometry.faceLengths();
    const n2io::LengthType pool = geometry.faceVertexLayoutIndices().length();
    const n2io::LengthType faceLookupLength = heldFaceCount(geometry);
    if (faceLookupLength != faceOffsets.length() || faceLookupLength != faceLengths.length()) {
        char note[256];
        std::snprintf(note,
                      sizeof(note),
                      "geometry/mesh %u: malformed fragment - face lookup columns sized apart (faceOffsets %llu, "
                      "faceLengths %llu); exporting the common prefix",
                      mesh,
                      static_cast<unsigned long long>(faceOffsets.length()),
                      static_cast<unsigned long long>(faceLengths.length()));
        addNote(report, Report::Code::ParallelColumnsSizedApart, note);
    }
    // The faces whose span the pool does not hold whole, and the lowest of
    // them.
    std::uint32_t facesPast = 0;
    std::uint32_t firstFacePast = 0;
    for (std::uint32_t f = static_cast<std::uint32_t>(faceLookupLength); f-- > 0u;) {
        const std::uint32_t offset = faceOffsets[f];
        const std::uint32_t length = heldLength(offset, faceLengths[f], pool);
        if (length != faceLengths[f]) {
            ++facesPast;
            firstFacePast = f;
        }
        write(f, offset, length);
    }
    if (facesPast != 0u) {
        char note[256];
        std::snprintf(note,
                      sizeof(note),
                      "geometry/mesh %u: malformed fragment - %u face(s) span past the faceVertexLayoutIndices (%llu) "
                      "pool, the first face %u at [%u, %llu); exporting each one's prefix inside the pool",
                      mesh,
                      facesPast,
                      static_cast<unsigned long long>(pool),
                      firstFacePast,
                      faceOffsets[firstFacePast],
                      static_cast<unsigned long long>(faceOffsets[firstFacePast]) + faceLengths[firstFacePast]);
        addNote(report, Report::Code::LookupSpansPastPool, note);
    }
}

// The one walk stating an index list slot by slot. `forEachHeld` gives an
// entry its slot: the first slot of the order naming its id, once - to the
// first entry holding it, so an id a second time, in the order or in a
// table, is given none. `forEachUnheld` then visits, ascending, every slot
// given to no entry: one of no id, of an id a slot ahead of it names, of an
// id no entry holds. `slotOf` is pidToFormatIdx of the order and `slots` the
// order's length: every slot given is below `slots`, whatever the length.
class OrderSlotWalk {
public:
    using SlotMap = pma::UnorderedMap<n2io::PersistentId, std::uint16_t>;

    OrderSlotWalk(const SlotMap& slotOf, std::size_t slots, const pma::PolyAllocator<char>& alloc) :
        slotOf_{&slotOf},
        taken_(slots, std::uint8_t{0}, alloc) {
    }

    // The walk reads `slotOf` to its end: a temporary would not outlive it.
    OrderSlotWalk(SlotMap&& slotOf, std::size_t slots, const pma::PolyAllocator<char>& alloc) = delete;

    // Over the tables `viewFn(chunk)` of the chunks `chunks` walks, in turn:
    // `chunkVisit(table, chunk)` once per table reads the columns of the
    // chunk and returns the `visit(entry, slot)` called per entry given a
    // slot. `visit` runs after `chunkVisit` returned: it holds the columns
    // by copy and no local of `chunkVisit` by reference.
    template<class ViewFn, class TChunkVisit>
    void forEachHeld(ViewFn viewFn, const ChunkLODs& chunks, TChunkVisit&& chunkVisit) {
        chunks.visitChunks([&](n2io::UnitId chunk) {
            const auto table = viewFn(chunk);
            const auto ids = table.ids();
            const auto visit = chunkVisit(table, chunk);
            for (std::uint32_t entry = 0; entry < ids.length(); ++entry) {
                const auto at = slotOf_->find(ids[entry]);
                if (at == slotOf_->end() || taken_[at->second] != 0u) {
                    continue;
                }
                taken_[at->second] = 1u;
                visit(entry, at->second);
            }
            return true;
        });
    }

    template<class TVisit>
    void forEachUnheld(TVisit&& visit) const {
        for (std::size_t slot = 0; slot < taken_.size(); ++slot) {
            if (taken_[slot] == 0u) {
                visit(static_cast<std::uint16_t>(slot));
            }
        }
    }

private:
    const SlotMap* slotOf_;
    pma::Vector<std::uint8_t> taken_;
};

}  // namespace impl

// The runtime indexes its control buffer - raw, PSD, ML and RBF pose
// controls end to end - in 16 bits: at most this many controls.
constexpr std::uint32_t kRuntimeControlSpan = 0xFFFFu;

// Judges, before any write, that the rig's raw, PSD, ML and RBF pose
// controls together fit kRuntimeControlSpan; more would wrap every 16-bit
// runtime index the import forms over them, so the import refuses, naming
// the counts.
bool numControlsGate(const dna::Reader& reader);

// Judges that the fragment's raw, PSD, ML and RBF controls - the
// recorded DNA enumerations the export numbers - together fit
// kRuntimeControlSpan; more would wrap every 16-bit runtime index the
// export forms over them, so the export refuses, naming the counts.
bool numControlsGate(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc);

// Judges, before any write, that no vertex of a mesh skin the DNA export
// writes carries more than kIndexListSpan influences; the length would
// wrap in the writer's count, so the export refuses, naming the first.
bool influenceLengthGate(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc);

// Judges, before any write, that every index an ML operation's parameters
// carry - a Gather's or Scatter's runtime control index, an MLP's network
// index - fits the 16-bit width the runtime and the import address it by;
// a wider value names no control or network and narrowed would name
// another's slot, so the import refuses, naming the op and the parameter.
bool mlOperationIndexWidthGate(const dna::Reader& reader);

// Before any write: the ML joints entries and the scatters of `roles`,
// each over the reader's LODs, are a table a 32-bit offset addresses
// (lodTableLengthOf), else the import refuses, naming the table, the LODs
// and its length.
bool mlLodTablesWidthGate(const dna::Reader& reader, const LegacyMLControlRoles& roles);

// Judges, before any write, whether a legacy ML joint module's rotation type
// survives the import: DNA3 keeps it only through the module's stored
// rotation outputs - the paired entries naming a joint in range whose
// control a scatter writes - so a Quaternion-typed module storing no
// rotation output refuses (a Euler-typed one without rotation outputs is
// the legacy default and round-trips).
bool mlJointsRotationTypeGate(const dna::Reader& reader, const LegacyMLControlRoles& roles);

// Judges, before any write, whether each joint component the ML joints
// entries pair a final MLP's outputs to has one writer among the Scatter
// ops depending on that MLP: two such scatters listed at one LOD writing
// one joint's translation, rotation or scale are two writers of it, so the
// import refuses, naming the scatters, the MLP, the joint, the component
// and the LOD.
bool mlScattersSharingAComponentGate(const dna::Reader& reader,
                                     const LegacyMLControlRoles& roles,
                                     const pma::PolyAllocator<char>& alloc);

// Before any write: LegacyMLControlRoles::unstorable is refused, naming
// the writer, the joint, the component, the two entries and the LODs. A
// row prefix cutting a component: DNA3 writes a component whole. An
// attribute whose active entry of one scatter shifts between LODs: the
// component's other rows stay one entry over LODs its rows of that
// attribute split, a second writer of the component where they meet.
bool mlUnstorableComponentGate(const dna::Reader& reader, const LegacyMLControlRoles& roles);

// The legacy reader bounds a neutral joint transform by its x array and
// indexes the y and z arrays unchecked, so no neutral transform is read
// from a reader stating component arrays of unequal length: the transform
// stating them (translation ahead of rotation) with the three lengths, or
// None.
struct NeutralJointComponents {
    enum class Transform : std::uint8_t {
        None,
        Translation,
        Rotation
    };

    Transform transform;
    std::size_t xs;
    std::size_t ys;
    std::size_t zs;
};

inline NeutralJointComponents unequalNeutralJointComponents(const dna::DefinitionReader& reader) {
    const NeutralJointComponents stated[] = {
        {NeutralJointComponents::Transform::Translation,
         reader.getNeutralJointTranslationXs().size(),
         reader.getNeutralJointTranslationYs().size(),
         reader.getNeutralJointTranslationZs().size()},
        {NeutralJointComponents::Transform::Rotation,
         reader.getNeutralJointRotationXs().size(),
         reader.getNeutralJointRotationYs().size(),
         reader.getNeutralJointRotationZs().size()},
    };
    for (const NeutralJointComponents& components : stated) {
        if (components.ys != components.xs || components.zs != components.xs) {
            return components;
        }
    }
    return NeutralJointComponents{NeutralJointComponents::Transform::None, 0u, 0u, 0u};
}

// Judges, before any write, whether every ML joints pairing whose input a
// scatter writes names a joint the fragment resolves (name first, leftovers
// by ordinal): a joint index in range resolving to no joint has no row to
// live in, so the import refuses, naming the output position, the scatter
// and the joint. A fresh import assigns every joint first and the merge guard
// requires equal joint counts, so importDNABytes's call never refuses; an ML
// import into a fragment lacking the joint does.
bool mlJointsPairingGate(const dna::Reader& reader,
                         const LegacyMLControlRoles& roles,
                         const dna3::Fragment& fragment,
                         std::uint16_t numLODs,
                         const pma::PolyAllocator<char>& alloc);

// Per legacy ML control index: 1 when the control is written by a scatter
// (a legacy net's outputs or an ext Scatter op's parameters), paired to a
// joint in range by an ML joints entry the import keeps, and referenced by nothing else -
// no delta group, blend shape / animated map mapping, PSD, RBF pose or
// gather input, and no ML control the fragment already carries under its
// name (an import-as-merge consumer). Such a control exists only to carry
// the network's output to the joint; the import stores the pairing as a
// TransformScatter output and assigns no MLControl for it, leaving its
// slot null in the DNA ML control list - which is how every later pass
// recognises a fused slot.
pma::Vector<std::uint8_t> fusedMLControlsOf(const dna::Reader& reader,
                                            const LegacyMLControlRoles& roles,
                                            const dna3::Fragment& fragment,
                                            const pma::PolyAllocator<char>& alloc);

// The DNA import's step once every pass has placed the scatter outputs:
// records, in the slot names of DNA's ML control list and in place of any
// the entry holds, the legacy name of each fused control that
// dna3MLBehaviorToDNA would name otherwise - the export's own naming, run
// on the fragment as it stands, is the one derivation of a fused control's
// stand-in name. Where that export refuses, every fused control keeps its
// legacy name. A fused control the file names with the empty string keeps
// none - an empty name cell is a slot with no name - and the export names
// it as it derives: one Loss entry of `report` counts them. False when the
// engine refused a name; none is then recorded and nothing reported.
bool dnaMLControlNamesToDNA3(const dna::MachineLearnedBehaviorReader& reader,
                             dna3::Fragment& fragment,
                             Report& report,
                             const pma::PolyAllocator<char>& alloc);

// The outputs an MLP op's network produces: its last layer's. False for an
// MLP naming no network or a layerless one.
bool
numMLPOutputsOf(const dna::Reader& reader, std::uint16_t mlType, std::uint16_t opSet, std::uint16_t op, std::size_t& outputs);

// The outputs an MLP op computes at LOD `lod`: its parameters are [net] or
// [net, rows(layer0, lod0..), ..., rows(lastLayer, lod0..)] and the runtime
// evaluates only the first rows[lastLayer][lod] of the last layer there
// (fewer than numLayers x numLODs entries mean every row), never more
// than the network produces. `fallback` is one past the last position a
// consuming Scatter reads.
std::size_t mlpOutputRowsAtLod(const dna::Reader& reader,
                               std::uint16_t mlType,
                               std::uint16_t opSet,
                               std::uint16_t op,
                               std::uint16_t lod,
                               std::size_t fallback);

// The evaluator writes at most this many positions of an MLP's output
// vector - its per-LOD row count and the runtime buffer index are 16-bit -
// so a concatenation saturates here and nothing at or past it is written.
constexpr std::uint32_t kMLOutputPositionSpan = 0xFFFFu;

// The legacy evaluator writes the MLP op (mlType, opSet, op)'s outputs by
// position in ONE vector: the parameters of every Scatter op naming it
// among its dependencies, concatenated over the sets after opSet
// ascending, ops ascending, once per naming dependency entry.
// `visit(set, op, offset)` sees each entry with its first parameter's
// position in that vector.
template<class TVisit>
void
visitConcatenatedScatters(const dna::Reader& reader, std::uint16_t mlType, std::uint16_t opSet, std::uint16_t op, TVisit visit) {
    const std::uint16_t numSets = reader.getMLOperationSetCount(mlType);
    std::uint32_t offset = 0;
    for (std::uint16_t set = static_cast<std::uint16_t>(opSet + 1u); set < numSets; ++set) {
        for (std::uint16_t scatter = 0; scatter < reader.getMLOperationCount(mlType, set); ++scatter) {
            if (reader.getMLOperationType(mlType, set, scatter) != dna::MachineLearnedBehaviorOperationType::Scatter) {
                continue;
            }
            const auto depSets = reader.getMLOperationDependencyOperationSetIndices(mlType, set, scatter);
            const auto depOps = reader.getMLOperationDependencyOperationIndices(mlType, set, scatter);
            const std::size_t numDeps = std::min(depSets.size(), depOps.size());
            for (std::size_t dep = 0; dep < numDeps; ++dep) {
                if (depSets[dep] != opSet || depOps[dep] != op) {
                    continue;
                }
                visit(set, scatter, offset);
                offset = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                    kMLOutputPositionSpan,
                    static_cast<std::uint64_t>(offset) + reader.getMLOperationParameters(mlType, set, scatter).size()));
            }
        }
    }
}

// Whether `reader` counts operation (opSet, op) of `mlType`: a set below the
// type's getMLOperationSetCount and an operation below that set's
// getMLOperationCount. The reader counts both in 16 bits and returns an
// operation's type past them, so a dependency names an operation only where
// this holds.
bool countsMLOperation(const dna::MachineLearnedBehaviorExtReader& reader,
                       std::uint16_t mlType,
                       std::uint16_t opSet,
                       std::uint16_t op);

// The MLP ops a Scatter op names among its dependencies, in dependency
// order, once per naming entry: `visit(entry, set, op, producer)`, `entry`
// the entry's position in the dependency list. `producer` holds for an op
// of a set ahead of the scatter's: the evaluator has run no later set when
// it writes the scatter, so those alone are its producers.
template<class TVisit>
void visitMLPDependencies(const dna::MachineLearnedBehaviorExtReader& reader,
                          std::uint16_t mlType,
                          std::uint16_t opSet,
                          std::uint16_t op,
                          TVisit visit) {
    const auto depSets = reader.getMLOperationDependencyOperationSetIndices(mlType, opSet, op);
    const auto depOps = reader.getMLOperationDependencyOperationIndices(mlType, opSet, op);
    const std::size_t numDeps = std::min(depSets.size(), depOps.size());
    for (std::size_t i = 0; i < numDeps; ++i) {
        if (countsMLOperation(reader, mlType, depSets[i], depOps[i]) &&
            reader.getMLOperationType(mlType, depSets[i], depOps[i]) == dna::MachineLearnedBehaviorOperationType::MLP) {
            visit(i, depSets[i], depOps[i], depSets[i] < opSet);
        }
    }
}

// The entries of an ML op's dependency list the import stores, in authored
// order: `visit(set, op)`. A Scatter op with a producer stores no entry
// naming an MLP op that is none: the evaluator has not run it when it
// writes the scatter, so it feeds nothing. Every other op stores its list
// as authored.
template<class TVisit>
void visitStoredMLDependencies(const dna::MachineLearnedBehaviorExtReader& reader,
                               std::uint16_t mlType,
                               std::uint16_t opSet,
                               std::uint16_t op,
                               TVisit visit) {
    const auto depSets = reader.getMLOperationDependencyOperationSetIndices(mlType, opSet, op);
    const auto depOps = reader.getMLOperationDependencyOperationIndices(mlType, opSet, op);
    const std::size_t numDeps = std::min(depSets.size(), depOps.size());
    bool produced = false;
    if (reader.getMLOperationType(mlType, opSet, op) == dna::MachineLearnedBehaviorOperationType::Scatter) {
        visitMLPDependencies(reader, mlType, opSet, op, [&produced](std::size_t, std::uint16_t, std::uint16_t, bool producer) {
            produced = produced || producer;
        });
    }
    std::size_t next = 0;
    if (produced) {
        visitMLPDependencies(reader, mlType, opSet, op, [&](std::size_t entry, std::uint16_t, std::uint16_t, bool producer) {
            if (producer) {
                return;
            }
            for (; next < entry; ++next) {
                visit(depSets[next], depOps[next]);
            }
            next = entry + 1u;
        });
    }
    for (; next < numDeps; ++next) {
        visit(depSets[next], depOps[next]);
    }
}

// A Scatter op's producer: the first producer visitMLPDependencies visits.
// DNA3 holds one producer per scatter, so the import reads the scatter's
// rows from this MLP's output vector and its row prefix alone; the
// evaluator also lets every other producer write the outputs, which the
// import reports dropped. False when none.
bool firstMLPDependencyOf(const dna::Reader& reader,
                          std::uint16_t mlType,
                          std::uint16_t opSet,
                          std::uint16_t op,
                          std::uint16_t& mlpSet,
                          std::uint16_t& mlpOp);

// The position of a Scatter op's first parameter in its producer's output
// vector - that of its LAST entry naming the producer: the evaluator writes
// the scatter's parameters once per entry and the last write stands - and
// 0 for a scatter without a producer.
std::uint32_t scatterConcatenationOffset(const dna::Reader& reader, std::uint16_t mlType, std::uint16_t opSet, std::uint16_t op);

// The outputs a Scatter op writes at LOD `lod`: those of its `numOutputs`
// parameters whose position in the copy the rows read (the last one, from
// `offset`, its scatterConcatenationOffset) the producer's row prefix
// computes there - every output when the producer
// carries no row counts, or when the scatter has none. A prefix reaching an
// earlier copy alone makes the evaluator write outputs the rows cannot
// read from there, so these are not live - keeping the twin from inventing
// a row the source never applied - and the import reports the write.
std::size_t scatterOutputsAtLod(const dna::Reader& reader,
                                std::uint16_t mlType,
                                std::uint16_t opSet,
                                std::uint16_t op,
                                std::uint32_t offset,
                                std::uint16_t lod,
                                std::size_t numOutputs);

// False when mlJointsPairingGate refuses, before any write, when a mesh
// region's mesh is in no unit, when a network a mesh region names is listed
// at some LOD and not at the mesh's LOD alone, or when the engine refuses an
// id or a resize of the pass. Under `report`:
// a joint pairing whose input no scatter writes and a network no MLP names
// are dropped, a scatter output naming a control the rig does not carry
// gets no row, fused controls out of scatter order swap controls on export,
// a legacy LOD listing disagreeing with joint residency yields to it, an
// MLP row prefix ending inside the copies of a scatter naming the MLP more
// than once is dropped, so is what a scatter's MLPs beyond its producer
// write, and so are a scatter's outputs past its producer's width; rows placed on a joint the legacy lists at no LOD are kept
// under one Repair entry per joint, a scatter listed at other LODs than its
// MLP where the MLP's rows reach its outputs keeps its own listing under
// one Repair entry per scatter, and an ext op listed at a LOD where no
// output of it is used is stored and listed where it is used - its listing
// kept where no LOD of it is - under one Repair entry per op; the pairings
// `roles` drops are dropped under one Loss entry.
bool dnaMLBehaviorToDNA3(const dna::Reader& reader,
                         const LegacyMLControlRoles& roles,
                         std::uint16_t numLODs,
                         std::uint16_t numMeshes,
                         dna3::Fragment& fragment,
                         Report& report,
                         const pma::PolyAllocator<char>& alloc);

// MachineLearnedBehavior reverse. LOD 0 is the canonical full namespace
// (coarser LODs are subsets). Legacy-mirror sources emit legacy +
// legacy-mirror Ext; real-Ext sources emit the actual op graph. The legacy
// module types are derived: translation / scale Vector, rotation from the
// outputs' family. False when the outputs mix both rotation families, carry
// an attribute outside the layout, or a layer's activation is Invalid -
// legacy DNA cannot express it - and when the graphs outnumber the 65535
// Ext ML types, or the networks the 65535 neural networks, its 16-bit
// indices name. A graph without operations after the last graph with any
// has no type the writer states: dropped, one Loss entry (the one graph of
// a netless legacy rig is the mirror's, authored again by the import). A
// network of rows stored behind an operation they do not continue - an
// edit removed it - has no recorded listing: it is listed at the LODs of
// the unit holding its first operation, one Loss entry per network.
bool dna3MLBehaviorToDNA(const dna3::Fragment& fragment,
                         dna::MachineLearnedBehaviorWriter& legacy,
                         dna::MachineLearnedBehaviorExtWriter& ext,
                         std::uint16_t numLODs,
                         std::uint16_t finestLOD,
                         std::uint16_t numMeshes,
                         Report& report,
                         DNALayersWritten& written,
                         const pma::PolyAllocator<char>& alloc);

// Geometry: MeshGeometryUnit / MeshSkinUnit / BlendShapeTargetsUnit, all
// per-LOD; each row's `meshId` back-refs the same LOD's `MeshIdTable`,
// whose declared count columns this pass authors for every DNA mesh.
// Cross-unit PID resolution uses name -> PID lookups built after
// dnaDefinitionToDNA3 runs. DNA's one UV channel is the UVSet "uv0".
// Like the behavior pass, indexes the reader's parallel arrays by the bounds
// importDNABytes's cross-array gates established; it is an authoring pass
// behind that gate, not a reader of untrusted bytes. Under `report`:
// component arrays of unequal length zip to the shortest, and a blend-shape
// target's vertex indices out of order are sorted with their deltas. False,
// reported, when a grow refuses.
bool dnaGeometryToDNA3(const dna::GeometryReader& reader,
                       const dna::DefinitionReader& defReader,
                       std::uint16_t numLODs,
                       dna3::Fragment& fragment,
                       Report& report,
                       const pma::PolyAllocator<char>& alloc);

// Reverse: resolve back-ref PIDs to DNA flat-global indices. Cumulative walk
// over LODs 0..numLODs (numLODs: the chunk that states no LOD) matches
// dna3DefinitionToDNA's global ordering.
void dna3GeometryToDNA(const dna3::Fragment& fragment,
                       dna::GeometryWriter& writer,
                       std::uint16_t numLODs,
                       Report& report,
                       const pma::PolyAllocator<char>& alloc);

// Top-level importer importDNABytes() (public API) lives in
// src/dna3tools/ConvertDNA.cpp.

// Look up a metadata value by key; true and populates `out` on hit.
bool findMetadataValue(const dna3::Descriptor<dna3::ReadOnly>& desc, const char* key, impl::String& out);

// Descriptor layer back to DNA.
void dna3DescriptorToDNA(const dna3::Fragment& fragment,
                         dna::DescriptorWriter& writer,
                         std::uint16_t finestLOD,
                         DNALayersWritten& written,
                         const pma::PolyAllocator<char>& alloc);

// Reconstruct DNA's flat-global namespace + per-LOD index lists from DNA3
// per-LOD slot maps: DNA's list at LOD L = every object active at L.
template<class TView>
struct ReconstructedNamespace {
    pma::Vector<impl::String> globalNames;
    pma::Vector<pma::Vector<std::uint16_t>> perLodIndices;

    explicit ReconstructedNamespace(const pma::PolyAllocator<char>& alloc) :
        globalNames{impl::makeVec<impl::String>(alloc)},
        perLodIndices{impl::makeVec<pma::Vector<std::uint16_t>>(alloc)} {
    }
};

// `table` is the id table `getView` reads, the one whose LOD policy the
// per-LOD lists follow.
template<class GetView>
inline ReconstructedNamespace<int> reconstructPerLodNamespace(const dna3::Fragment& fragment,
                                                              GetView&& getView,
                                                              n2io::UnitType table,
                                                              std::uint16_t numLODs,
                                                              const pma::PolyAllocator<char>& alloc) {
    ReconstructedNamespace<int> out{alloc};
    out.perLodIndices.resize(numLODs);
    // Sort by pid.ordinal() to recover DNA's flat authoring order (forward
    // assigns PIDs in DNA-g order; DNA3-authored objects get stable ordinals
    // after the imported range). Every object enters the flat namespace; the
    // per-LOD lists follow its placement.
    struct Entry {
        n2io::PersistentId pid;
        impl::String name;
        std::uint32_t chunk;
    };
    auto entries = impl::makeVec<Entry>(alloc);
    const ChunkLODs chunks{fragment, table, alloc};
    chunks.visitChunks([&](n2io::UnitId chunk) {
        if (!chunks.isOwnerChunk(chunk)) {
            return true;
        }
        const auto view = getView(chunk);
        const auto ids = view.ids();
        const auto names = view.names();
        for (std::uint32_t i = 0; i < ids.length(); ++i) {
            const auto nm = entryAt(names, i, n2io::Buffer<const char>{});
            N2IO_IGNORE_USELESS_CAST_PUSH
            entries.push_back({ids[i], impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc), chunk});
            N2IO_IGNORE_USELESS_CAST_POP
        }
        return true;
    });
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.pid.ordinal() < b.pid.ordinal(); });
    for (const auto& e : entries) {
        const std::uint16_t globalIdx = static_cast<std::uint16_t>(out.globalNames.size());
        out.globalNames.push_back(e.name);
        visitActiveLODs(fragment, table, e.chunk, numLODs, [&out, globalIdx](n2io::UnitId L) {
            out.perLodIndices[L].push_back(globalIdx);
            return true;
        });
    }
    return out;
}

// The definition an importer indexes by: a number of LODs that leaves the
// chunk that states no LOD a 16-bit index (every per-LOD table of either importer is sized
// numLODs + 1), and a parent index (`parentOf(g)`) per joint inside the
// joint table. A file failing either is refused before the first write,
// reported as `importer`'s.
template<class ParentFn>
inline bool definitionGate(const char* importer, std::uint16_t numLODs, std::uint16_t numJoints, ParentFn parentOf) {
    if (numLODs >= 0xFFFFu) {
        std::fprintf(stderr,
                     "%s: a LOD count of %u leaves no index for the chunk that states no LOD; the import refuses\n",
                     importer,
                     static_cast<unsigned>(numLODs));
        return false;
    }
    for (std::uint16_t g = 0; g < numJoints; ++g) {
        const std::uint16_t pg = parentOf(g);
        if (pg >= numJoints) {
            std::fprintf(stderr,
                         "%s: joint %u names parent %u of a table of %u; the import refuses\n",
                         importer,
                         static_cast<unsigned>(g),
                         static_cast<unsigned>(pg),
                         static_cast<unsigned>(numJoints));
            return false;
        }
    }
    return true;
}

// Definition layer back to DNA.
bool dna3DefinitionToDNA(const dna3::Fragment& fragment,
                         dna::DefinitionWriter& writer,
                         std::uint16_t finestLOD,
                         Report& report,
                         const pma::PolyAllocator<char>& alloc);

// Behavior layer back to DNA (schema units -> DNA's parallel-array setters).
// A joint's quaternion family converts to Euler per column; false when a
// joint's rotation rows mix the two families in one chunk - legacy DNA
// cannot express it.
bool dna3BehaviorToDNA(const dna3::Fragment& fragment,
                       dna::BehaviorWriter& writer,
                       std::uint16_t finestLOD,
                       Report& report,
                       const pma::PolyAllocator<char>& alloc);

// Top-level serializer exportDNAStream() (public API) lives in
// src/dna3tools/ConvertDNA.cpp.

}  // namespace dna3tools
