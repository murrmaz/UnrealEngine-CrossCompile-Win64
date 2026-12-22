// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "riglogic5/TypeDefs.h"
#include "riglogic5/riglogic/Modules.h"
#include "riglogic5/types/Aliases.h"
#include "riglogic5/types/EulerConvention.h"

#include <dna3/LODSets.h>

#include <n2io/TypeDefs.h>
#include <n2io/Unit.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>

namespace rl5 {

// Whether every unit of `unitType` a fragment lists at id 0 is loaded, none listed included: what a read of
// the unit asks first. `found`, where not null, receives the unit the lookup finds: none where none is listed and
// where versions of it are.
bool unitReadable(const Fragment& fragment, UnitType unitType, n2io::Unit* found = nullptr);
// Whether the descriptor DNA3's accessors read is Ready and its bytes end ahead of its LOD count.
bool descriptorEndsAheadOfNumLODs(const Fragment& fragment);
bool descriptorReadable(const Fragment& fragment);

// The sequence and unit are read under Euler rotation only, whatever the rows store, so the Configuration decides
// whether a descriptor outside its enums is read (DNA3's RotationConventionInvalid checks it only on a fragment
// storing Euler rows); an unauthored descriptor reads Invalid, and an Euler rig whose angles have no unit is
// refused rather than defaulted.
Result conventionOf(const Fragment& fragment, RotationType rotationType, EulerConvention* convention);

// Whether every unit of `unitTypes` the fragment lists at `unitId` is loaded, none listed included. One enumeration,
// no allocation, no descriptor read.
bool unitsReadable(const Fragment& fragment, ConstArrayView<UnitType> unitTypes, n2io::UnitId unitId);

template<std::size_t N>
bool unitsReadable(const Fragment& fragment, const UnitType (&unitTypes)[N], n2io::UnitId unitId) {
    return unitsReadable(fragment, ConstArrayView<UnitType>{unitTypes, N}, unitId);
}

// One module's units of a fragment a compile or a widths reader reads (`CompileContext::published`): `chunks` by chunk
// id, null where none, and `singleton`, its Singleton unit, with what the compilation that made it stated of it, Source
// where none is; all empty at create and for a module the rig does not hold.
struct ModuleUnits {
    UnitType unitType;
    UnitType singletonUnitType;
    ConstArrayView<const ComputeUnit*> chunks;
    const ComputeUnit* singleton;
    UnitRepresentation singletonRepresentation;

    // The unit `CompilationId` names (`type`, `unitId`); null where none is, past `chunks` and of a third type included.
    const ComputeUnit* at(UnitType type, n2io::UnitId unitId) const {
        if (type == unitType) {
            return (unitId < chunks.size()) ? chunks[static_cast<std::size_t>(unitId)] : nullptr;
        }
        return ((type == singletonUnitType) && (type != UnitType{}) && (unitId == 0u)) ? singleton : nullptr;
    }
};

// Chunk `id`'s stated set, dna3::kNoLOD's where it cannot be read and past the stated sets.
dna3::LODSet setAt(const dna3::LODSets& sets, n2io::UnitId id);

// The sets the fragment's descriptor states; none where `descriptorReadable` is false or DNA3's extents gate does not hold
// the descriptor's LOD columns within its bytes, the columns then not read: callers ahead of any check of the fragment
// (the rig units, a create) read no set past the unit.
dna3::LODSets lodSetsOf(const Fragment& fragment);

// The set holding LOD `lod` alone.
inline dna3::LODSet lodSetOf(std::uint32_t lod) {
    return dna3::LODSet{dna3::LODRange{lod, lod}, {}};
}

inline bool holdsALOD(const dna3::LODSet& set) {
    return set.span.first <= set.span.last;
}

// The span of `set`'s LODs, dna3::kNoLOD for a set holding none.
dna3::LODRange spanOf(const dna3::LODSet& set);

// The LODs 0 through `numLODs` - 1, dna3::kNoLOD for none: the range of a declared LOD count.
dna3::LODRange lodsBelow(std::uint32_t numLODs);

// LOD 0 through the last of `span`, dna3::kNoLOD for an empty span: the LODs a table indexed by LOD from 0 covers.
dna3::LODRange lodsThrough(dna3::LODRange span);

// The number of LODs `set` holds, its gaps' none of them.
std::uint32_t numLODsOf(const dna3::LODSet& set);

// Whether `outer` holds every LOD of `inner`; false for an `inner` holding no LOD. Both canonical, as
// dna3::LODSets hands them out.
bool holdsEvery(const dna3::LODSet& outer, const dna3::LODSet& inner);

// Whether `a` orders ahead of `b`: by the first LOD of its span, then the last, then its gaps, lexicographically, each
// by its first LOD and then its last. Two canonical sets are equivalent only where they are one set.
bool setAhead(const dna3::LODSet& a, const dna3::LODSet& b);

// Whether `unitTypes` names `unitType`: compared in place, the lists asked being a type or a few.
inline bool namesType(ConstArrayView<UnitType> unitTypes, UnitType unitType) {
    for (const UnitType named : unitTypes) {
        if (named == unitType) {
            return true;
        }
    }
    return false;
}

// Every unit a fragment lists, from one enumeration, and the LOD sets its descriptor states, read with it: `ready`
// marks the chunks holding a Ready unit among the `numChunks` the stated sets name, up to the last id the fragment
// carries, so a unit at or past them is dropped and sizes nothing; `of`
// iterates, for as long as the enumeration lives, the Ready units of a partitioned type whose stated set holds
// every LOD of a set - a dna3 object or row is stored once, at the chunk whose set is every LOD it is active at,
// so a compile of chunk c reads the units whose set holds c's, and a LOD the units whose set holds it -, in
// dna3algo::coarser's order, so a Source that concatenates the units' authored rows reproduces RigLogic 4's row
// order; a unit whose set cannot be read, or at an id past the stated sets, holds no LOD and no `of` holds it;
// `listed` answers whether a unit of one of `unitTypes` sits at `id`, loaded or not, and `unitsReadable` whether
// every such unit is loaded, each from the units listed at `id` alone; `listedFiner` whether one is listed at another
// chunk whose stated set chunk `unitId`'s holds every LOD of: a compile of that chunk reads `unitId`'s units, so the
// module keeps (`ComputeUnitFlags::Kept`) what they hold, none where the descriptor is not readable; `numLODs` is the number of
// LODs the fragment declares, zero for none and where `descriptorReadable` is false, the descriptor then not read, nor its sets:
// none is stated and `of` holds nothing; `setsRefused` whether a chunk's set holds a LOD at or past `numLODs`, or two chunks
// state one set holding a LOD.
class ResidentUnits {
public:
    struct Entry {
        UnitType unitType;  // deltaBlocks
        n2io::UnitId id;    // 3
        bool ready;         // false while Unfetched or Pending
    };

    // A Ready unit holding a LOD; its set is read from `sets()` by its id where `of` filters, so an entry costs what
    // its type and id do.
    struct Evaluated {
        UnitType unitType;
        n2io::UnitId id;
    };

    // The Ready units of one type whose set holds every LOD of `subject`.
    class UnitIds {
    public:
        class Iterator {
        public:
            using iterator_category = std::forward_iterator_tag;
            using value_type = n2io::UnitId;
            using difference_type = std::ptrdiff_t;
            using pointer = const n2io::UnitId*;
            using reference = const n2io::UnitId&;

            Iterator(const Evaluated* at_, const Evaluated* end_, const dna3::LODSets* sets_, const dna3::LODSet* subject_);
            reference operator*() const {
                return at->id;
            }
            Iterator& operator++();
            Iterator operator++(int);
            bool operator==(const Iterator& rhs) const {
                return at == rhs.at;
            }
            bool operator!=(const Iterator& rhs) const {
                return at != rhs.at;
            }

        private:
            const Evaluated* at;
            const Evaluated* stop;
            const dna3::LODSets* sets;
            const dna3::LODSet* subject;
        };

        UnitIds(const Evaluated* first_, const Evaluated* end_, const dna3::LODSets& sets_, const dna3::LODSet& subject_);
        Iterator begin() const;
        Iterator end() const;
        bool empty() const;

    private:
        const Evaluated* first;
        const Evaluated* last;
        dna3::LODSets sets;
        dna3::LODSet subject;
    };

    ResidentUnits(const Fragment& fragment, MemoryResource* memRes);

    const Vector<std::uint8_t>& ready() const;
    std::uint32_t numChunks() const;
    // Chunk `chunk`'s stated set; dna3::kNoLOD's where it cannot be read and past numChunks().
    dna3::LODSet setOf(n2io::UnitId chunk) const;
    UnitIds of(UnitType unitType, const dna3::LODSet& subject) const;
    const dna3::LODSets& sets() const;
    bool descriptorReadable() const;
    std::uint32_t numLODs() const;
    bool listed(ConstArrayView<UnitType> unitTypes, std::uint32_t id) const;
    bool unitsReadable(ConstArrayView<UnitType> unitTypes, std::uint32_t id) const;
    bool listedFiner(ConstArrayView<UnitType> unitTypes, n2io::UnitId unitId) const;
    // Whether chunk `chunk`'s stated set holds every LOD of another chunk's: a compile of that one reads `chunk`'s units.
    bool holdsAFinerSet(n2io::UnitId chunk) const;
    // The set a module's Singleton unit stands at: every LOD the fragment declares, none where it declares none.
    dna3::LODSet declaredSet() const;
    bool setsRefused() const;

    template<std::size_t N>
    bool unitsReadable(const UnitType (&unitTypes)[N], std::uint32_t id) const {
        return unitsReadable(ConstArrayView<UnitType>{unitTypes, N}, id);
    }

    template<std::size_t N>
    bool listed(const UnitType (&unitTypes)[N], std::uint32_t id) const {
        return listed(ConstArrayView<UnitType>{unitTypes, N}, id);
    }

    template<std::size_t N>
    bool listedFiner(const UnitType (&unitTypes)[N], n2io::UnitId unitId) const {
        return listedFiner(ConstArrayView<UnitType>{unitTypes, N}, unitId);
    }

    // The units listed at `id`: one span of `entries`, the units at or past the size of `ready()` in one span.
    ConstArrayView<Entry> listedAt(std::uint32_t id) const {
        const std::size_t span = std::min<std::size_t>(id, readyIds.size());
        return ConstArrayView<Entry>{entries.data() + entryOffsets[span],
                                     static_cast<std::size_t>(entryOffsets[span + 1ul] - entryOffsets[span])};
    }

    // `visit(id)` for each unit of one of `unitTypes` listed at a chunk `listedFiner` looks for, in the listing's order,
    // while it returns true: false where one returned false.
    template<class TVisit>
    bool visitListedFiner(ConstArrayView<UnitType> unitTypes, n2io::UnitId unitId, TVisit visit) const {
        const dna3::LODSet coarser = setOf(unitId);
        for (const Entry& entry : entries) {
            if ((entry.id != unitId) && (entry.id < numChunks()) && namesType(unitTypes, entry.unitType) &&
                holdsEvery(coarser, setOf(entry.id)) && !visit(entry.id)) {
                return false;
            }
        }
        return true;
    }

private:
    // Every listed unit, by id: those at id c from entryOffsets[c] to entryOffsets[c + 1], those at or past the
    // size of `readyIds` in its last span.
    Vector<Entry> entries;
    Vector<std::uint32_t> entryOffsets;
    Vector<std::uint8_t> readyIds;  // readyIds[id] = 1 while a Ready unit sits at id
    bool readable;                  // descriptorReadable(fragment)
    bool refused;                   // `setsRefused`
    std::uint32_t declared;         // the descriptor's declared number of LODs, zero where it is not readable
    dna3::LODSets lodSets;          // views into the descriptor, as long-lived as `entries`' listing
    Vector<n2io::UnitId> holders;   // the chunks whose stated set holds a LOD, in `setAhead`'s order
    Vector<Evaluated> evaluated;    // the Ready units holding a LOD, by type, each in dna3algo::coarser's order
};

// The enumeration behind a compile's `CompileContext::loaded` and its module's units behind `CompileContext::published`, for
// the built-in Sources, which their tests read without a rig.
struct CompileContextAccess {
    static const ResidentUnits& units(const CompileContext& context);
    static const ModuleUnits& published(const CompileContext& context);
};

}  // namespace rl5
