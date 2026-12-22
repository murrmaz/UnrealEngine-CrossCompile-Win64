// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

// Activity over the per-LOD keyed tables follows from placement alone
// (dna3algo::lodsOf): an entry is active at the LODs of its chunk's set, so
// an importer places an object in the chunk whose set is the LODs its
// source lists it at - the chunk whose set holds none for an object listed
// nowhere - and a listing no chunk's set equals rides the format's LOD set.

#include "dna3tools/Containers.h"
#include "dna3tools/FormatGate.h"
#include "dna3tools/Objects.h"
#include "dna3tools/ReportAccess.h"

#include <dna3tools/Report.h>

#include <dna3/Backing.h>
#include <dna3/Fragment.h>
#include <dna3/LODSets.h>
#include <dna3/views/Descriptor.h>
#include <dna3algo/LODs.h>
#include <dna3algo/Objects.h>

#include <arrayview/ArrayView.h>

#include <n2io/Image.h>
#include <n2io/Macros.h>
#include <n2io/Manifest.h>
#include <n2io/PersistentId.h>
#include <n2io/Schema.h>
#include <n2io/TypeDefs.h>
#include <pma/PolyAllocator.h>
#include <pma/TypeDefs.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3tools {

// The LOD axis every per-LOD table is read and written over: the
// descriptor's numLODs, 0 for a fragment stating none - the stored chunks
// imply no LOD.
inline std::uint16_t resolveNumLODs(const dna3::Fragment& fragment) {
    const auto declared = fragment.descriptor().numLODs();
    return static_cast<std::uint16_t>(declared < 0x10000u ? declared : 0xFFFFu);
}

// The chunks the converters' 16-bit chunk index names.
constexpr std::uint32_t kChunkIndexSpan = 0x10000u;

// The chunks any walk of a per-chunk table may reach: those the chunk index
// names, and of a fragment stating no LOD (resolveNumLODs) chunk 0 alone,
// the chunk of no LOD - no reader or export reads a chunk past it.
inline std::uint32_t chunkIndexSpanOf(const dna3::Fragment& fragment) {
    return resolveNumLODs(fragment) != 0u ? kChunkIndexSpan : 1u;
}

// The number of chunks a walk of a per-chunk table reads: every stored
// chunk below chunkIndexSpanOf.
inline std::uint32_t chunkSpanOf(const dna3::Fragment& fragment) {
    return std::min<std::uint32_t>(fragment.unitIdSpan(), chunkIndexSpanOf(fragment));
}

// The unit ids an import of a file stating `numLODs` LODs reads a
// per-chunk table over: every stored chunk, and the file's LOD axis where
// that is the longer.
inline n2io::UnitId unitIdSpanOf(const dna3::Fragment& fragment, std::uint16_t numLODs) {
    return std::max<n2io::UnitId>(chunkSpanOf(fragment), numLODs);
}

// The gate of a converter that names a chunk in 16 bits, asked ahead of
// its first read the span sizes: false, reported under `caller` as the
// refusal of its `verb`, where the unit span exceeds the chunk index - a
// unit is stored past the last chunk that index names.
inline bool unitSpanGate(const char* caller, const char* verb, const dna3::Fragment& fragment) {
    const auto span = fragment.unitIdSpan();
    if (span <= kChunkIndexSpan) {
        return true;
    }
    std::fprintf(stderr, "%s: a unit span of %u exceeds the chunk index; the %s refuses\n", caller, span, verb);
    return false;
}

// The set of each chunk of a Partitioned table: the one reader of the last
// LOD a chunk's set holds and of the chunk whose set is one LOD alone. A
// chunk whose set holds no LOD below the axis holds none. Over the axis of
// 0 it holds chunk 0 alone, the chunk of no LOD: ownChunkOf and
// ownerChunkOf name it and no LOD reaches it. Every reader and writer of a
// per-LOD table names its chunk through it, never an LOD as a unit id. It
// holds no view: a structural edit of the fragment leaves it true until the
// edit restates the sets.
class ChunkLODs {
public:
    static constexpr n2io::UnitId kNoChunk = 0xFFFFFFFFu;

    // The sets `fragment` states for `table` (dna3algo::lodsOf, asked once a
    // chunk), every chunk up to the longest of the stored span
    // (chunkSpanOf), the lodSpans stated below chunkIndexSpanOf and the
    // descriptor's numLODs, the axis lodsOf reads, with one chunk past it. A
    // chunk whose LODs lodsOf refuses holds none.
    ChunkLODs(const dna3::Fragment& fragment, n2io::UnitType table, const pma::PolyAllocator<char>& alloc) :
        numLODs_{resolveNumLODs(fragment)},
        sets_{impl::makeVec<ChunkSet>(alloc)},
        own_{impl::makeVec<n2io::UnitId>(alloc)},
        owner_{impl::makeVec<n2io::UnitId>(alloc)},
        order_{impl::makeVec<n2io::UnitId>(alloc)} {
        const std::uint32_t stated = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(fragment.descriptor().lodSpans().length(), std::uint64_t{chunkIndexSpanOf(fragment)}));
        sets_.resize(std::max({chunkSpanOf(fragment), stated, std::uint32_t{numLODs_} + 1u}), ChunkSet{});
        own_.assign(std::uint32_t{numLODs_} + 1u, n2io::UnitId{kNoChunk});
        owner_.assign(std::uint32_t{numLODs_} + 1u, n2io::UnitId{kNoChunk});
        // Local, so no vtable is emitted in every translation unit (-Wweak-vtables).
        class Collect final : public dna3algo::LODRangeEnumerator {
        public:
            explicit Collect(ChunkSet* set) :
                set_{set} {
            }

            bool visit(const dna3::LODRange& range) override {
                if (set_->ranges == 0u) {
                    set_->first = range.first;
                }
                set_->last = range.last;
                ++set_->ranges;
                return true;
            }

        private:
            ChunkSet* set_;
        };
        for (n2io::UnitId chunk = 0u; chunk < sets_.size(); ++chunk) {
            ChunkSet& set = sets_[chunk];
            Collect collect{&set};
            if (dna3algo::lodsOf(fragment, n2io::UnitKey{table, n2io::VersionType{0u}, chunk}, &collect).status !=
                dna3algo::Status::Ok) {
                set = ChunkSet{};
            }
        }
        indexChunks();
    }

    // The sets of the standard layout of `numLODs` LODs
    // (dna3algo::standardSpanOf), the one every import writes its entries
    // at (importTargetGate): what a judgement of a legacy file asks ahead of
    // the import's first write, before a fragment states them.
    ChunkLODs(std::uint16_t numLODs, const pma::PolyAllocator<char>& alloc) :
        numLODs_{numLODs},
        sets_{impl::makeVec<ChunkSet>(alloc)},
        own_{impl::makeVec<n2io::UnitId>(alloc)},
        owner_{impl::makeVec<n2io::UnitId>(alloc)},
        order_{impl::makeVec<n2io::UnitId>(alloc)} {
        sets_.resize(std::max(std::uint32_t{2u} * numLODs_, std::uint32_t{numLODs_} + 1u), ChunkSet{});
        own_.assign(std::uint32_t{numLODs_} + 1u, n2io::UnitId{kNoChunk});
        owner_.assign(std::uint32_t{numLODs_} + 1u, n2io::UnitId{kNoChunk});
        for (n2io::UnitId chunk = 0u; chunk < sets_.size(); ++chunk) {
            const dna3::LODRange span = dna3algo::standardSpanOf(numLODs_, chunk);
            if (span.first <= span.last) {
                sets_[chunk].first = span.first;
                sets_[chunk].last = span.last;
                sets_[chunk].ranges = 1u;
            }
        }
        indexChunks();
    }

    n2io::UnitId length() const {
        return static_cast<n2io::UnitId>(sets_.size());
    }

    // The last LOD below the axis `chunk`'s set holds: the axis, numLODs -
    // where the objects no LOD uses are placed - for a set holding none
    // below it.
    std::uint16_t ownerOf(n2io::UnitId chunk) const {
        if (statesNone(chunk)) {
            return numLODs_;
        }
        return static_cast<std::uint16_t>(std::min<std::uint32_t>(sets_[chunk].last, numLODs_ - 1u));
    }

    // The first chunk whose set is LOD `lod` alone; for a LOD at or past the
    // axis the first whose set holds no LOD below it. kNoChunk where no
    // chunk's is: a writer asks everyLODHasOwnChunk first, as the accessor
    // would create the unit it names.
    n2io::UnitId ownChunkOf(std::uint32_t lod) const {
        return own_[lod < numLODs_ ? lod : numLODs_];
    }

    // The chunk of an object active at LODs 0 to `lod` and no other:
    // the first whose set is the one range [0, `lod`], for the last LOD below
    // the axis the first reaching it, past it or not; for a LOD at or past
    // the axis the first whose set holds no LOD below it. kNoChunk where no
    // chunk's is: a writer asks everyLODHasOwnerChunk first.
    n2io::UnitId ownerChunkOf(std::uint32_t lod) const {
        return owner_[lod < numLODs_ ? lod : numLODs_];
    }

    // The chunk of an object active at the LODs `activity` holds (ascending)
    // and no other: the owner chunk for a set [0, l], the own chunk for a
    // set of one LOD, else the first chunk whose set is that one range, the
    // chunk stating no LOD for an empty set. Where no chunk states the set
    // (a gap, or no such chunk) the smallest standard chunk holding it, the
    // owner chunk of its last LOD, `*exact` (may be null) then false.
    n2io::UnitId chunkOf(const pma::Vector<n2io::UnitId>& activity, bool* exact) const {
        if (activity.empty()) {
            return chunkOfRange(numLODs_, numLODs_, exact);
        }
        const bool range = activity.back() - activity.front() + 1u == activity.size();
        if (range) {
            return chunkOfRange(activity.front(), activity.back(), exact);
        }
        if (exact != nullptr) {
            *exact = false;
        }
        return ownerChunkOf(activity.back());
    }

    // Hands `visit` the chunks whose sets cover the LODs `activity` holds
    // (ascending) exactly and pairwise disjoint: per span of consecutive
    // LODs the chunk stating it, else the own chunk of each of its LODs;
    // the chunk stating no LOD for an empty set. An entry stored once in
    // each is active at those LODs and paired with no copy of itself.
    template<typename Visit>
    void visitCoverOf(const pma::Vector<n2io::UnitId>& activity, Visit visit) const {
        if (activity.empty()) {
            visit(chunkOfRange(numLODs_, numLODs_, nullptr));
            return;
        }
        for (std::size_t first = 0u; first < activity.size();) {
            std::size_t last = first;
            while (last + 1u < activity.size() && activity[last + 1u] == activity[last] + 1u) {
                ++last;
            }
            bool exact = false;
            const n2io::UnitId chunk = chunkOfRange(activity[first], activity[last], &exact);
            if (exact) {
                visit(chunk);
            }
            for (std::size_t k = first; !exact && k <= last; ++k) {
                visit(ownChunkOf(activity[k]));
            }
            first = last + 1u;
        }
    }

    // The chunk of an object active wherever chunk `a` or `b` states it is:
    // chunkOf of the union of their sets; the chunk stating no LOD adds none;
    // `a` itself where `b` is `a`, the one chunk stating exactly that set.
    n2io::UnitId unionOf(n2io::UnitId a, n2io::UnitId b) const {
        if (a == b) {
            return a;
        }
        const bool noneA = statesNone(a);
        const bool noneB = statesNone(b);
        if (noneA || noneB) {
            return noneA ? b : a;
        }
        const ChunkSet& sa = sets_[a];
        const ChunkSet& sb = sets_[b];
        const std::uint32_t lastA = std::min<std::uint32_t>(sa.last, numLODs_ - 1u);
        const std::uint32_t lastB = std::min<std::uint32_t>(sb.last, numLODs_ - 1u);
        const std::uint32_t first = std::min(sa.first, sb.first);
        const std::uint32_t last = std::max(lastA, lastB);
        const bool joined = std::max(sa.first, sb.first) <= std::min(lastA, lastB) + 1u;
        return joined ? chunkOfRange(first, last, nullptr) : ownerChunkOf(last);
    }

    // Whether LOD `lod`, below the axis, lies in the span `chunk`'s set
    // reaches (every chunk chunkOf and unionOf name states one range). A set
    // stating none fails the span test unasked: an empty one's first lies past
    // its last, any other's first at or past the axis.
    bool holds(n2io::UnitId chunk, std::uint32_t lod) const {
        return chunk < sets_.size() && lod >= sets_[chunk].first && lod <= sets_[chunk].last && lod < numLODs_;
    }

    // Whether the spans chunks `a` and `b`'s sets reach share a LOD below the
    // axis: an entry of each is active at that LOD beside the other's.
    bool coActive(n2io::UnitId a, n2io::UnitId b) const {
        if (statesNone(a) || statesNone(b)) {
            return false;
        }
        const std::uint32_t lastA = std::min<std::uint32_t>(sets_[a].last, numLODs_ - 1u);
        const std::uint32_t lastB = std::min<std::uint32_t>(sets_[b].last, numLODs_ - 1u);
        return std::max(sets_[a].first, sets_[b].first) <= std::min(lastA, lastB);
    }

    // Whether `a` orders before `b` in the order visitChunks walks.
    bool coarser(n2io::UnitId a, n2io::UnitId b) const {
        return dna3algo::coarser(lodSetOf(a), a, lodSetOf(b), b);
    }

    // True where `chunk` is the chunk ownerChunkOf names for the last LOD of
    // its set: the chunks a format stating at each LOD what is active from
    // LOD 0 down to it (DNA) can state, the chunk stating no LOD with them;
    // a reader of that format names every other chunk unheld.
    bool isOwnerChunk(n2io::UnitId chunk) const {
        return chunk < sets_.size() && ownerChunkOf(ownerOf(chunk)) == chunk;
    }

    // True where `chunk` is the chunk chunkOf names for the one range it
    // states, holding a LOD below the axis: every chunk chunkOf and unionOf
    // name for a set of LODs, the owner chunks among them.
    bool isChunkOfItsSet(n2io::UnitId chunk) const {
        if (statesNone(chunk) || sets_[chunk].ranges != 1u) {
            return false;
        }
        const ChunkSet& set = sets_[chunk];
        return chunkOfRange(set.first, std::min<std::uint32_t>(set.last, numLODs_ - 1u), nullptr) == chunk;
    }

    // Hands `visit` every chunk of length(), coarsest first
    // (dna3algo::coarser): the one order a reader walks the chunks in, so
    // what it reads follows the stated sets, never the unit ids. `visit`
    // returns false to stop; false when it stopped.
    template<class TVisit>
    bool visitChunks(TVisit&& visit) const {
        for (const n2io::UnitId chunk : order_) {
            if (!visit(chunk)) {
                return false;
            }
        }
        return true;
    }

    bool everyLODHasOwnChunk() const {
        return holdsEvery(own_);
    }

    bool everyLODHasOwnerChunk() const {
        return holdsEvery(owner_);
    }

private:
    static bool holdsEvery(const pma::Vector<n2io::UnitId>& byLOD) {
        for (const n2io::UnitId chunk : byLOD) {
            if (chunk == kNoChunk) {
                return false;
            }
        }
        return true;
    }

    struct ChunkSet {
        std::uint32_t first = 1u;
        std::uint32_t last = 0u;
        std::uint32_t ranges = 0u;
    };

    // From the sets, each chunk in ascending order: the own and owner chunk
    // of each LOD and the order visitChunks walks.
    void indexChunks() {
        for (n2io::UnitId chunk = 0u; chunk < sets_.size(); ++chunk) {
            const ChunkSet& set = sets_[chunk];
            const bool none = set.ranges == 0u || set.first >= numLODs_;
            const bool one = !none && set.ranges == 1u && set.first == set.last;
            const std::uint32_t lod = none ? numLODs_ : set.first;
            if ((none || one) && own_[lod] == kNoChunk) {
                own_[lod] = chunk;
            }
            const bool prefix = !none && set.ranges == 1u && set.first == 0u;
            const std::uint32_t greatest = none ? numLODs_ : ownerOf(chunk);
            if ((none || prefix) && owner_[greatest] == kNoChunk) {
                owner_[greatest] = chunk;
            }
            order_.push_back(chunk);
        }
        std::sort(order_.begin(), order_.end(), [this](n2io::UnitId a, n2io::UnitId b) {
            return dna3algo::coarser(lodSetOf(a), a, lodSetOf(b), b);
        });
    }

    // A chunk past length() or whose set holds no LOD below the axis.
    bool statesNone(n2io::UnitId chunk) const {
        return chunk >= sets_.size() || sets_[chunk].ranges == 0u || sets_[chunk].first >= numLODs_;
    }

    // chunkOf of the one range [`first`, `last`]; `first` at the axis: the
    // chunk stating no LOD.
    n2io::UnitId chunkOfRange(std::uint32_t first, std::uint32_t last, bool* exact) const {
        n2io::UnitId chunk = kNoChunk;
        if (first >= numLODs_ || first == 0u) {
            chunk = ownerChunkOf(first >= numLODs_ ? numLODs_ : last);
        } else if (first == last) {
            chunk = ownChunkOf(first);
        }
        for (n2io::UnitId c = 0u; chunk == kNoChunk && c < sets_.size(); ++c) {
            if (sets_[c].ranges == 1u && sets_[c].first == first && sets_[c].last == last) {
                chunk = c;
            }
        }
        if (exact != nullptr) {
            *exact = chunk != kNoChunk;
        }
        return chunk != kNoChunk ? chunk : ownerChunkOf(last);
    }

    // The span `chunk`'s set reaches, the one fact coarser orders by; a set
    // holding no LOD below the axis states none.
    dna3::LODSet lodSetOf(n2io::UnitId chunk) const {
        if (statesNone(chunk)) {
            return dna3::LODSet{dna3::kNoLOD, {}};
        }
        const ChunkSet& set = sets_[chunk];
        return dna3::LODSet{dna3::LODRange{set.first, std::min<std::uint32_t>(set.last, numLODs_ - 1u)}, {}};
    }

    std::uint16_t numLODs_;
    pma::Vector<ChunkSet> sets_;
    // By LOD, numLODs the last: what ownChunkOf and ownerChunkOf return.
    pma::Vector<n2io::UnitId> own_;
    pma::Vector<n2io::UnitId> owner_;
    // Every chunk of length(), coarsest first: what visitChunks walks.
    pma::Vector<n2io::UnitId> order_;
};

// The entries of a per-LOD array from LOD `finestLOD` on; none when the
// array ends before it.
template<class T>
inline av::ConstArrayView<T> fromFinestLOD(const pma::Vector<T>& perLod, std::uint16_t finestLOD) {
    const std::size_t first = std::min<std::size_t>(finestLOD, perLod.size());
    return av::ConstArrayView<T>{perLod.data() + first, perLod.size() - first};
}

// False when the image did not evict the unit `key` names, by its exact
// (type, version, id) - the list form of Fragment::evict takes every
// version at the coordinate: a backing that cannot evict answers Ok with
// nothing evicted.
inline bool evictUnit(dna3::Fragment& fragment, n2io::UnitKey key) {
    const n2io::ExactUnitFilter named{key.type, key.version, key.id};
    return fragment.evict(&named).data == 1u;
}

// True once the image holds no TUnit, a Singleton a prune left with no
// entry; a unit of another version is not this schema's to judge and stays.
template<class TUnit>
bool evictEmptied(dna3::Fragment& fragment) {
    const dna3::Fragment& cfrag = fragment;
    const n2io::UnitKey key{TUnit::type(), TUnit::version(), n2io::UnitId{0u}};
    if (n2io::indexTableOf(dna3::ext::image(&cfrag))->get(key, cfrag.assetId(), cfrag.fragmentId()) == nullptr) {
        return true;
    }
    if (evictUnit(fragment, key)) {
        return true;
    }
    std::fprintf(stderr, "pruneFormatUnits: removing the emptied %s unit refused\n", TUnit::unitLabel());
    return false;
}

// Hands `onLOD` each LOD below `numLODs` of the ranges dna3algo::lodsOf
// hands for the unit of `table` at `unit` in `fragment`, in their order.
// `onLOD` returns false to stop. `fragment` passed conversionGated.
template<class OnLOD>
void
visitActiveLODs(const dna3::Fragment& fragment, n2io::UnitType table, n2io::UnitId unit, std::uint16_t numLODs, OnLOD onLOD) {
    class Clipped final : public dna3algo::LODRangeEnumerator {
    public:
        Clipped(std::uint32_t axis, OnLOD& consumer) :
            axis_{axis},
            consumer_{&consumer} {
        }

        bool visit(const dna3::LODRange& range) override {
            const std::uint32_t end = range.last < axis_ ? range.last + 1u : axis_;
            for (std::uint32_t L = range.first; L < end; ++L) {
                if (!(*consumer_)(L)) {
                    return false;
                }
            }
            return true;
        }

    private:
        std::uint32_t axis_;
        OnLOD* consumer_;
    };
    Clipped clipped{numLODs, onLOD};
    const dna3algo::Result lods = dna3algo::lodsOf(fragment, n2io::UnitKey{table, n2io::VersionType{0u}, unit}, &clipped);
    assert((lods.status == dna3algo::Status::Ok || lods.status == dna3algo::Status::Cancelled) &&
           "visitActiveLODs: a fragment conversionGated refuses");
    static_cast<void>(lods);
}

// The LODs of the axis `numLODs` (resolveNumLODs) a unit of `table` at
// `unit` is active at in `fragment` (dna3algo::lodsOf), ascending.
inline pma::Vector<n2io::UnitId> activityOf(const dna3::Fragment& fragment,
                                            n2io::UnitType table,
                                            n2io::UnitId unit,
                                            std::uint16_t numLODs,
                                            const pma::PolyAllocator<char>& alloc) {
    auto out = impl::makeVec<n2io::UnitId>(alloc);
    visitActiveLODs(fragment, table, unit, numLODs, [&out](n2io::UnitId L) {
        out.push_back(L);
        return true;
    });
    return out;
}

// Whether `listing`, ascending, is exactly activityOf's set, in its order;
// a listing naming a LOD at or past the axis is never that set.
inline bool sameActivity(const dna3::Fragment& fragment,
                         n2io::UnitType table,
                         n2io::UnitId unit,
                         std::uint16_t numLODs,
                         const pma::Vector<n2io::UnitId>& listing) {
    std::size_t k = 0;
    bool same = true;
    visitActiveLODs(fragment, table, unit, numLODs, [&](n2io::UnitId L) {
        same = k < listing.size() && listing[k] == L;
        ++k;
        return same;
    });
    return same && k == listing.size();
}

// perLod[L] = the ascending ranks (`rankOf`) of the objects of `type`
// active at L, for every L < numLODs; an object without a rank is
// skipped. A LOD whose walk did not cover every unit it evaluates (an
// unfetched unit) lists the loaded units' objects: one Coverage entry on
// `report` names every such LOD of `subject`, the table.
inline pma::Vector<pma::Vector<std::uint16_t>> activeRanksPerLod(
    const dna3::Fragment& fragment,
    n2io::ObjectType type,
    std::uint16_t numLODs,
    const pma::UnorderedMap<n2io::PersistentId, std::uint16_t>& rankOf,
    const char* subject,
    Report& report,
    const pma::PolyAllocator<char>& alloc) {
    auto perLod = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);
    perLod.resize(numLODs);
    auto incomplete = impl::makeString(alloc);
    for (std::uint16_t L = 0; L < numLODs; ++L) {
        auto& list = perLod[L];
        const dna3algo::Result walked =
            forEachActiveObject(fragment, type, L, [&](n2io::PersistentId id, const dna3algo::ObjectSlot& /*at*/) {
                const auto rank = rankOf.find(id);
                if (rank != rankOf.end()) {
                    list.push_back(rank->second);
                }
                return true;
            });
        if (walked.status == dna3algo::Status::Incomplete) {
            char lod[16];
            std::snprintf(lod, sizeof(lod), "%s%u", incomplete.empty() ? "" : ", ", static_cast<unsigned>(L));
            incomplete += lod;
        }
        std::sort(list.begin(), list.end());
    }
    if (!incomplete.empty()) {
        auto note = impl::makeString(subject, std::strlen(subject), alloc);
        note += ": not every unit LOD(s) ";
        note += incomplete;
        note += " evaluate is loaded; the list of each holds the loaded units' objects";
        addNote(report, Report::Code::LODUnitsNotAllLoaded, note.c_str());
    }
    return perLod;
}

}  // namespace dna3tools
