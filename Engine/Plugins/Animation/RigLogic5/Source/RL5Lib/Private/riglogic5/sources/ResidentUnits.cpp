// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "riglogic5/sources/ResidentUnits.h"

#include "riglogic5/sources/IdTables.h"

#include <dna3/ExtensionImpl.h>
#include <dna3/FiltersImpl.h>
#include <dna3/Schema.h>
#include <dna3/Views.h>
#include <dna3algo/LODs.h>

#include <n2io/Manifest.h>
#include <n2io/Unit.h>

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <numeric>

namespace rl5 {

namespace {

struct ListedUnits : n2io::Enumerator {
    Vector<ResidentUnits::Entry>* entries;
    Vector<std::uint8_t>* ready;

    ListedUnits(Vector<ResidentUnits::Entry>* entries_, Vector<std::uint8_t>* ready_) :
        entries{entries_},
        ready{ready_} {
    }

    bool visit(n2io::Unit unit) override {
        const bool loaded = (unit.status() == n2io::UnitStatus::Ready);
        entries->push_back(ResidentUnits::Entry{unit.type(), unit.id(), loaded});
        if (loaded && (unit.id() < ready->size())) {
            (*ready)[unit.id()] = 1u;
        }
        return true;
    }
};

// The order `of` iterates the Ready units in: by type, each type's coarsest first.
struct OrdersBefore {
    const dna3::LODSets* sets;

    bool operator()(const ResidentUnits::Evaluated& a, const ResidentUnits::Evaluated& b) const {
        return (a.unitType != b.unitType) ? (a.unitType > b.unitType)
                                          : dna3algo::coarser(setAt(*sets, a.id), a.id, setAt(*sets, b.id), b.id);
    }
};

// False at the first listed unit of a wanted type not loaded at `id`.
struct WantedUnitsLoaded : n2io::Enumerator {
    ConstArrayView<UnitType> unitTypes;
    n2io::UnitId id;
    bool loaded;

    WantedUnitsLoaded(ConstArrayView<UnitType> unitTypes_, n2io::UnitId id_) :
        unitTypes{unitTypes_},
        id{id_},
        loaded{true} {
    }

    bool visit(n2io::Unit unit) override {
        if ((unit.status() != n2io::UnitStatus::Ready) && (unit.id() == id) && namesType(unitTypes, unit.type())) {
            loaded = false;
        }
        return loaded;
    }
};

}  // namespace

dna3::LODSet setAt(const dna3::LODSets& sets, n2io::UnitId id) {
    dna3::LODSet set{};
    sets.setOf(id, &set);
    return set;
}

dna3::LODSets lodSetsOf(const Fragment& fragment) {
    if (!descriptorReadable(fragment)) {
        return dna3::LODSets{};
    }
    const dna3::impl::FragmentContext context{fragment};
    return (context.sets == dna3::impl::FragmentContext::Sets::Held) ? context.statement : dna3::LODSets{};
}

dna3::LODRange spanOf(const dna3::LODSet& set) {
    return holdsALOD(set) ? set.span : dna3::kNoLOD;
}

dna3::LODRange lodsThrough(dna3::LODRange span) {
    return (span.first <= span.last) ? dna3::LODRange{0u, span.last} : dna3::kNoLOD;
}

dna3::LODRange lodsBelow(std::uint32_t numLODs) {
    return (numLODs == 0u) ? dna3::kNoLOD : dna3::LODRange{0u, numLODs - 1u};
}

std::uint32_t numLODsOf(const dna3::LODSet& set) {
    n2io::LengthType held = spanOf(set).length();
    for (const dna3::LODRange& gap : set.gaps) {
        held -= gap.length();
    }
    return static_cast<std::uint32_t>(held);
}

bool holdsEvery(const dna3::LODSet& outer, const dna3::LODSet& inner) {
    if (!holdsALOD(inner) || (outer.span.first > inner.span.first) || (outer.span.last < inner.span.last)) {
        return false;
    }
    // A canonical set holds both ends of its span and a LOD between any two of its gaps, so the part of an outer gap
    // inside the inner span is none of the inner set's LODs only where one inner gap covers it.
    for (const dna3::LODRange& gap : outer.gaps) {
        const std::uint32_t first = std::max(gap.first, inner.span.first);
        const std::uint32_t last = std::min(gap.last, inner.span.last);
        if (first > last) {
            continue;
        }
        const bool covered = std::any_of(inner.gaps.begin(), inner.gaps.end(), [first, last](const dna3::LODRange& own) {
            return (own.first <= first) && (last <= own.last);
        });
        if (!covered) {
            return false;
        }
    }
    return true;
}

bool setAhead(const dna3::LODSet& a, const dna3::LODSet& b) {
    const auto before = [](const dna3::LODRange& x, const dna3::LODRange& y) {
        return (x.first != y.first) ? (x.first < y.first) : (x.last < y.last);
    };
    if (before(a.span, b.span) || before(b.span, a.span)) {
        return before(a.span, b.span);
    }
    // By position over the shorter list, not std::lexicographical_compare over the views' pointers: gcc 6 at -O3 follows
    // a null view's pointer into the comparison (-Wnull-dereference).
    const std::size_t numGaps = std::min(a.gaps.size(), b.gaps.size());
    for (std::size_t i = 0u; i < numGaps; ++i) {
        if (before(a.gaps[i], b.gaps[i]) || before(b.gaps[i], a.gaps[i])) {
            return before(a.gaps[i], b.gaps[i]);
        }
    }
    return a.gaps.size() < b.gaps.size();
}

bool unitReadable(const Fragment& fragment, UnitType unitType, n2io::Unit* found) {
    const n2io::Unit unit = fragment.unit(unitType, 0u);
    if (found != nullptr) {
        *found = unit;
    }
    if (unit) {
        return unit.status() == n2io::UnitStatus::Ready;
    }
    // The enumeration tells a version of it not loaded.
    return unitsReadable(fragment, ConstArrayView<UnitType>{&unitType, 1ul}, 0u);
}

bool descriptorEndsAheadOfNumLODs(const Fragment& fragment) {
    // The load gates hold a unit's size to a multiple of its alignment alone, so that a check ahead of Structural
    // validation reads no byte past it. The entry asked is the one the accessors read where it is Ready, at the declared
    // unit version, whatever twin of it the table lists and whatever that twin's status.
    const n2io::Unit entry = fragment.unit(n2io::UnitKey{dna3::units::descriptor, dna3::format::DescriptorUnit::version(), 0u});
    return entry && (entry.status() == n2io::UnitStatus::Ready) &&
           (entry.size() < offsetof(dna3::format::DescriptorUnit, numLODs) + sizeof(dna3::format::DescriptorUnit::numLODs));
}

bool descriptorReadable(const Fragment& fragment) {
    return unitReadable(fragment, dna3::units::descriptor) && !descriptorEndsAheadOfNumLODs(fragment);
}

Result conventionOf(const Fragment& fragment, RotationType rotationType, EulerConvention* convention) {
    const auto descriptor = fragment.descriptor();
    const dna3::RotationMeasure unit = descriptor.rotationMeasure();
    *convention =
        EulerConvention{descriptor.rotationSequence(), descriptor.rotationSigns(), unit == dna3::RotationMeasure::Degree};
    if ((rotationType == RotationType::EulerAngles) &&
        (!tdm::rot_seq_valid(convention->sequence) ||
         ((unit != dna3::RotationMeasure::Degree) && (unit != dna3::RotationMeasure::Radian)))) {
        return Status::ModuleRefused;
    }
    return Status::Ok;
}

bool unitsReadable(const Fragment& fragment, ConstArrayView<UnitType> unitTypes, n2io::UnitId unitId) {
    WantedUnitsLoaded sink{unitTypes, unitId};
    fragment.enumerate(&sink);
    return sink.loaded;
}

ResidentUnits::UnitIds::Iterator::Iterator(const Evaluated* at_,
                                           const Evaluated* end_,
                                           const dna3::LODSets* sets_,
                                           const dna3::LODSet* subject_) :
    at{at_},
    stop{end_},
    sets{sets_},
    subject{subject_} {
    while ((at != stop) && !holdsEvery(setAt(*sets, at->id), *subject)) {
        ++at;
    }
}

ResidentUnits::UnitIds::Iterator& ResidentUnits::UnitIds::Iterator::operator++() {
    ++at;
    while ((at != stop) && !holdsEvery(setAt(*sets, at->id), *subject)) {
        ++at;
    }
    return *this;
}

ResidentUnits::UnitIds::Iterator ResidentUnits::UnitIds::Iterator::operator++(int) {
    Iterator before = *this;
    ++*this;
    return before;
}

ResidentUnits::UnitIds::UnitIds(const Evaluated* first_,
                                const Evaluated* end_,
                                const dna3::LODSets& sets_,
                                const dna3::LODSet& subject_) :
    first{first_},
    last{end_},
    sets{sets_},
    subject{subject_} {
}

ResidentUnits::UnitIds::Iterator ResidentUnits::UnitIds::begin() const {
    return Iterator{first, last, &sets, &subject};
}

ResidentUnits::UnitIds::Iterator ResidentUnits::UnitIds::end() const {
    return Iterator{last, last, &sets, &subject};
}

bool ResidentUnits::UnitIds::empty() const {
    return begin() == end();
}

ResidentUnits::ResidentUnits(const Fragment& fragment, MemoryResource* memRes) :
    entries{memRes},
    entryOffsets{memRes},
    readyIds{memRes},
    readable{rl5::descriptorReadable(fragment)},
    refused{false},
    declared{readable ? numDeclaredLODsOf(fragment.descriptor()) : 0u},
    lodSets{rl5::lodSetsOf(fragment)},
    holders{memRes},
    evaluated{memRes} {
    for (n2io::UnitId chunk = 0u; chunk < lodSets.numChunks(); ++chunk) {
        const dna3::LODSet set = setAt(lodSets, chunk);
        refused = refused || (holdsALOD(set) && (set.span.last >= declared));
        if (holdsALOD(set)) {
            holders.push_back(chunk);
        }
    }
    // Sorted, two chunks stating one set sit side by side.
    const dna3::LODSets& stating = lodSets;
    std::sort(holders.begin(), holders.end(), [&stating](n2io::UnitId a, n2io::UnitId b) {
        return setAhead(setAt(stating, a), setAt(stating, b));
    });
    for (std::size_t h = 1ul; (h < holders.size()) && !refused; ++h) {
        refused = !setAhead(setAt(lodSets, holders[h - 1ul]), setAt(lodSets, holders[h]));
    }
    readyIds.assign(static_cast<std::size_t>(std::min<std::size_t>(lodSets.numChunks(), fragment.unitIdSpan())),
                    std::uint8_t{0u});
    ListedUnits sink{&entries, &readyIds};
    fragment.enumerate(&sink);
    const dna3::LODSets& stated = lodSets;
    const auto evaluates = [&stated](const Entry& entry) {
        dna3::LODSet set{};
        return entry.ready && stated.setOf(entry.id, &set) && holdsALOD(set);
    };
    evaluated.reserve(static_cast<std::size_t>(std::count_if(entries.begin(), entries.end(), evaluates)));
    // The index lists a type's units by ascending id, so the walk read backwards is in `of`'s order where the sets
    // ascend with the ids, as the standard ones below the no-LOD chunk do; a listing that is not is sorted.
    for (auto entry = entries.rbegin(); entry != entries.rend(); ++entry) {
        if (evaluates(*entry)) {
            evaluated.push_back(Evaluated{entry->unitType, entry->id});
        }
    }
    const OrdersBefore ordersBefore{&stated};
    if (!std::is_sorted(evaluated.begin(), evaluated.end(), ordersBefore)) {
        std::sort(evaluated.begin(), evaluated.end(), ordersBefore);
    }
    // A counting sort by id, each id's units in the listing's order.
    const std::size_t lastSpan = readyIds.size();
    const auto spanOfEntry = [lastSpan](const Entry& entry) { return std::min<std::size_t>(entry.id, lastSpan); };
    entryOffsets.assign(lastSpan + 2ul, 0u);
    for (const Entry& entry : entries) {
        ++entryOffsets[spanOfEntry(entry) + 1ul];
    }
    std::partial_sum(entryOffsets.begin(), entryOffsets.end(), entryOffsets.begin());
    Vector<Entry> byId(entries.size(), Entry{}, entries.get_allocator());
    for (const Entry& entry : entries) {
        byId[entryOffsets[spanOfEntry(entry)]++] = entry;
    }
    // Each offset now ends its span: shifted, it begins the next.
    std::copy_backward(entryOffsets.begin(), entryOffsets.end() - 1, entryOffsets.end());
    entryOffsets[0] = 0u;
    entries.swap(byId);
}

const Vector<std::uint8_t>& ResidentUnits::ready() const {
    return readyIds;
}

ResidentUnits::UnitIds ResidentUnits::of(UnitType unitType, const dna3::LODSet& subject) const {
    const auto types =
        std::equal_range(evaluated.begin(), evaluated.end(), Evaluated{unitType, 0u}, [](const Evaluated& a, const Evaluated& b) {
            return a.unitType > b.unitType;
        });
    return UnitIds{evaluated.data() + (types.first - evaluated.begin()),
                   evaluated.data() + (types.second - evaluated.begin()),
                   sets(),
                   subject};
}

std::uint32_t ResidentUnits::numChunks() const {
    return static_cast<std::uint32_t>(std::min<std::size_t>(sets().numChunks(), UINT32_MAX));
}

dna3::LODSet ResidentUnits::setOf(n2io::UnitId chunk) const {
    return setAt(lodSets, chunk);
}

const dna3::LODSets& ResidentUnits::sets() const {
    return lodSets;
}

bool ResidentUnits::descriptorReadable() const {
    return readable;
}

std::uint32_t ResidentUnits::numLODs() const {
    return declared;
}

dna3::LODSet ResidentUnits::declaredSet() const {
    return dna3::LODSet{lodsBelow(declared), {}};
}

bool ResidentUnits::setsRefused() const {
    return refused;
}

bool ResidentUnits::listed(ConstArrayView<UnitType> unitTypes, std::uint32_t id) const {
    const ConstArrayView<Entry> at = listedAt(id);
    return std::any_of(at.begin(), at.end(), [unitTypes, id](const Entry& entry) {
        return (entry.id == id) && namesType(unitTypes, entry.unitType);
    });
}

bool ResidentUnits::unitsReadable(ConstArrayView<UnitType> unitTypes, std::uint32_t id) const {
    const ConstArrayView<Entry> at = listedAt(id);
    return std::none_of(at.begin(), at.end(), [unitTypes, id](const Entry& entry) {
        return !entry.ready && (entry.id == id) && namesType(unitTypes, entry.unitType);
    });
}

bool ResidentUnits::listedFiner(ConstArrayView<UnitType> unitTypes, n2io::UnitId unitId) const {
    return !visitListedFiner(unitTypes, unitId, [](n2io::UnitId) { return false; });
}

bool ResidentUnits::holdsAFinerSet(n2io::UnitId chunk) const {
    const dna3::LODSet own = setOf(chunk);
    const dna3::LODSets& stated = lodSets;
    const auto ahead = [&stated](n2io::UnitId holder, const dna3::LODSet& set) { return setAhead(setAt(stated, holder), set); };
    // A set `own` holds every LOD of begins at a LOD of `own` and ends at its last at the latest: in `holders`, each
    // first LOD's sets from the one holding that LOD alone, up to the first ending past `own`.
    auto at = holdsALOD(own) ? std::lower_bound(holders.begin(), holders.end(), lodSetOf(own.span.first), ahead) : holders.end();
    while (at != holders.end()) {
        const dna3::LODSet set = setAt(stated, *at);
        if (set.span.first > own.span.last) {
            return false;
        }
        if (set.span.last <= own.span.last) {
            if ((*at != chunk) && holdsEvery(own, set)) {
                return true;
            }
            ++at;
        } else if (set.span.first == own.span.last) {
            return false;
        } else {
            at = std::lower_bound(at, holders.end(), lodSetOf(set.span.first + 1u), ahead);
        }
    }
    return false;
}

}  // namespace rl5
