// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "riglogic5/TypeDefs.h"
#include "riglogic5/riglogic/Compilation.h"
#include "riglogic5/riglogic/Configuration.h"
#include "riglogic5/riglogic/ModuleTable.h"
#include "riglogic5/riglogic/Modules.h"
#include "riglogic5/riglogic/RigLogic.h"
#include "riglogic5/sources/IdTables.h"
#include "riglogic5/sources/ResidentUnits.h"
#include "riglogic5/types/AddressSpace.h"
#include "riglogic5/types/Aliases.h"
#include "riglogic5/types/TransformLayout.h"

#include <dna3/LODSets.h>
#include <dna3/Types.h>
#include <n2io/PersistentId.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

namespace rl5 {

class ResidentUnits;

constexpr std::size_t kNumAddressSpaces = 9ul;
// The scalar spaces lead the address spaces, Control to Intermediate.
constexpr std::size_t kNumScalarSpaces = static_cast<std::size_t>(AddressSpace::Intermediate) + 1ul;
constexpr std::size_t kNumControlTypes = 6ul;

inline std::size_t spaceIndex(AddressSpace addressSpace) {
    return static_cast<std::size_t>(addressSpace);
}

inline bool isScalar(AddressSpace addressSpace) {
    return spaceIndex(addressSpace) < kNumScalarSpaces;
}

// The one space whose slots take co-writers: Transform.
constexpr bool composes(AddressSpace addressSpace) {
    return addressSpace == AddressSpace::Transform;
}

constexpr std::size_t numComposingSpaces(std::size_t from = 0ul) {
    return (from == kNumAddressSpaces)
               ? 0ul
               : ((composes(static_cast<AddressSpace>(from)) ? 1ul : 0ul) + numComposingSpaces(from + 1ul));
}

// A chunk's stated orders and the slots it reads ahead of every writer are kept by slot alone.
static_assert(numComposingSpaces() == 1ul, "a stated after and a neutral read name a slot of the one composing space");

// The (asset, fragment) pair the rig keys a fragment by.
struct FragmentKey {
    AssetId assetId;
    FragmentId fragmentId;
};

inline bool operator==(FragmentKey a, FragmentKey b) {
    return (a.assetId == b.assetId) && (a.fragmentId == b.fragmentId);
}

inline bool operator!=(FragmentKey a, FragmentKey b) {
    return !(a == b);
}

// One reserved id table: `length` slots of `space` from `base`, one per object of `kind` in the table of
// `fragment` at unit id `lod`, a joint the Transform stride and an Intermediate object its width. Assigned by the
// reserve of any unit of that (fragment, LOD), so keyed by no unit type.
struct SlotBase {
    FragmentKey fragment;
    std::uint32_t lod;
    ObjectType kind;
    AddressSpace space;
    // Reserved, its objects holding no slot until its id table is read (by the length the fragment's compiled form lists).
    bool pending;
    Slot base;
    Slot length;

    bool holds(FragmentKey key, std::uint32_t id) const {
        return (fragment == key) && (lod == id);
    }
};

// The table of `kind` in `space` at (fragment, lod) among `bases`, null where none: one at most, a reserve assigning
// only a table none holds.
inline const SlotBase*
reservedTable(const Vector<SlotBase>& bases, FragmentKey fragment, std::uint32_t lod, ObjectType kind, AddressSpace space) {
    for (const SlotBase& base : bases) {
        if (base.holds(fragment, lod) && (base.kind == kind) && (base.space == space)) {
            return &base;
        }
    }
    return nullptr;
}

// The objects of one (fragment identity, kind, ordinal >> kSlotMapPageBits) to their first slot,
// paged as N2IO's SlotMap is: the prefix of the page's entries up to the highest assigned, entries
// [first, first + length) of its space's `AddressSpaceSlots::slots`.
struct SlotPage {
    PersistentId key;
    std::uint32_t first;
    std::uint16_t length;
};

static_assert(n2io::kSlotMapPageMask < std::numeric_limits<std::uint16_t>::max(), "a page's length takes 16 bits");

// `make` asserts past kMaxOrdinal, so an ordinal there is gated before the key is formed: such a
// stored id, which N2IO's unit-layout validator rejects, holds no slot.
inline PersistentId slotPageKey(PersistentId object) {
    return PersistentId::make(object.databaseId(),
                              object.assetId(),
                              object.fragmentId(),
                              object.objectType(),
                              object.ordinal() & ~n2io::kSlotMapPageMask);
}

inline bool beforePage(const SlotPage& page, PersistentId key) {
    return (page.key.hi < key.hi) || ((page.key.hi == key.hi) && (page.key.lo < key.lo));
}

// Slots [first, last) of `space`.
struct SlotRange {
    AddressSpace space;
    Slot first;
    Slot last;
};

// The two values a neutral takes: 1 where `one`, else 0.
inline float neutralValue(bool one) {
    return one ? 1.0f : 0.0f;
}

// The first Transform slot at or past `first` whose place in its joint, at `jointStride`, is `place`.
inline std::size_t firstSlotAt(std::size_t first, std::size_t place, std::size_t jointStride) {
    const std::size_t at = first % jointStride;
    return first + ((place >= at) ? (place - at) : (place + jointStride - at));
}

// Slots [first, last) of `space`, all reset to `neutralValue(one)`.
struct ClearRange {
    Slot first;
    Slot last;
    AddressSpace space;
    bool one;
};

static_assert(sizeof(ClearRange) == 6ul, "a clear is two slots, a space and its value");

// Appends to the ranges from `first` on, one step's: a range never joins an earlier step's.
inline void appendClear(Vector<ClearRange>* clears, std::size_t first, AddressSpace space, Slot slot, bool one) {
    if (clears->size() > first) {
        ClearRange& last = clears->back();
        if ((last.space == space) && (last.last == slot) && (last.one == one)) {
            last.last = static_cast<Slot>(slot + 1u);
            return;
        }
    }
    clears->push_back(ClearRange{slot, static_cast<Slot>(slot + 1u), space, one});
}

constexpr std::size_t kNoEntry = std::numeric_limits<std::size_t>::max();

// The objects of one address space to their slots: a joint's attributes follow its first slot in
// Transform; in a `widthed` space (Intermediate) `widths`, parallel to `slots`, holds the width of the object each
// entry assigns, however the object's table was reserved, every other space's object taking one slot.
struct AddressSpaceSlots {
    bool widthed;
    // Ascending by key.
    Vector<SlotPage> pages;
    // Every page's entries, a page's consecutive, kInvalidSlot where unassigned.
    Vector<Slot> slots;
    Vector<Slot> widths;

    AddressSpaceSlots(MemoryResource* memRes, bool widthed_) :
        widthed{widthed_},
        pages{memRes},
        slots{memRes},
        widths{memRes} {
    }

    // The entry of `slots` that `object` has, kNoEntry where its page holds none. `last`, where given, holds the page
    // the caller's previous object was found on, null ahead of the first, and takes this object's: a span of objects of
    // one page searches the pages once. It dies with the next `reach` or `copy`, which move the pages.
    std::size_t entryOf(PersistentId object, const SlotPage** last = nullptr) const {
        if (object.ordinal() > n2io::kMaxOrdinal) {
            return kNoEntry;
        }
        const PersistentId key = slotPageKey(object);
        const SlotPage* page = (last != nullptr) ? *last : nullptr;
        if ((page == nullptr) || (page->key != key)) {
            const auto found = std::lower_bound(pages.begin(), pages.end(), key, beforePage);
            if ((found == pages.end()) || (found->key != key)) {
                return kNoEntry;
            }
            page = &*found;
            if (last != nullptr) {
                *last = page;
            }
        }
        const std::size_t entry = object.ordinal() & n2io::kSlotMapPageMask;
        return (entry < page->length) ? (page->first + entry) : kNoEntry;
    }

    Slot slotOf(PersistentId object, const SlotPage** last = nullptr) const {
        const std::size_t entry = entryOf(object, last);
        return (entry == kNoEntry) ? kInvalidSlot : slots[entry];
    }

    // Grows the pages `objects` fall on to hold their entries, an object of width 0 (`objectWidths` parallel, empty
    // where every object takes slots) or past the ordinal ceiling aside, a page absent inserted at its key. The pages'
    // entries lie in key order end to end, so each page's entries move at most once: a table costs one pass over the
    // entries whatever its ordinal order.
    void reach(ConstArrayView<PersistentId> objects, ConstArrayView<std::uint32_t> objectWidths) {
        bool grown = false;
        for (std::size_t i = 0ul; i < objects.size(); ++i) {
            const PersistentId object = objects[i];
            if ((object.ordinal() > n2io::kMaxOrdinal) || ((objectWidths.size() != 0ul) && (objectWidths[i] == 0u))) {
                continue;
            }
            const PersistentId key = slotPageKey(object);
            auto page = std::lower_bound(pages.begin(), pages.end(), key, beforePage);
            if ((page == pages.end()) || (page->key != key)) {
                const auto first = (page == pages.end()) ? static_cast<std::uint32_t>(slots.size()) : page->first;
                page = pages.insert(page, SlotPage{key, first, 0u});
            }
            const auto length = static_cast<std::uint16_t>((object.ordinal() & n2io::kSlotMapPageMask) + 1u);
            if (length > page->length) {
                page->length = length;
                grown = true;
            }
        }
        if (!grown) {
            return;
        }
        // From the last page on, each page's held entries, [first, the next page's first), move to their place.
        std::size_t total = 0ul;
        for (const SlotPage& page : pages) {
            total += page.length;
        }
        std::size_t heldEnd = slots.size();
        slots.resize(total, kInvalidSlot);
        if (widthed) {
            widths.resize(total, Slot{0u});
        }
        std::size_t end = total;
        for (std::size_t p = pages.size(); p-- > 0ul;) {
            SlotPage& page = pages[p];
            const std::size_t heldFirst = page.first;
            const std::size_t first = end - page.length;
            const std::size_t held = heldEnd - heldFirst;
            const auto from = static_cast<std::ptrdiff_t>(heldFirst);
            const auto heldTo = static_cast<std::ptrdiff_t>(heldEnd);
            const auto kept = static_cast<std::ptrdiff_t>(first + held);
            const auto to = static_cast<std::ptrdiff_t>(end);
            std::copy_backward(slots.begin() + from, slots.begin() + heldTo, slots.begin() + kept);
            std::fill(slots.begin() + kept, slots.begin() + to, kInvalidSlot);
            if (widthed) {
                std::copy_backward(widths.begin() + from, widths.begin() + heldTo, widths.begin() + kept);
                std::fill(widths.begin() + kept, widths.begin() + to, Slot{0u});
            }
            page.first = static_cast<std::uint32_t>(first);
            end = first;
            heldEnd = heldFirst;
        }
    }

    // False, and nothing assigned, for an object that already holds a slot, which it keeps, and for one past the
    // ordinal ceiling. `reach` has grown the object's page to hold it.
    bool assign(PersistentId object, Slot slot, Slot width) {
        const std::size_t at = entryOf(object);
        assert((object.ordinal() > n2io::kMaxOrdinal) || (at != kNoEntry));
        if ((at == kNoEntry) || (slots[at] != kInvalidSlot)) {
            return false;
        }
        slots[at] = slot;
        if (widthed) {
            widths[at] = width;
        }
        return true;
    }

    // `from`'s contents on this map's own resource.
    void copy(const AddressSpaceSlots& from) {
        pages.assign(from.pages.begin(), from.pages.end());
        slots.assign(from.slots.begin(), from.slots.end());
        widths.assign(from.widths.begin(), from.widths.end());
    }
};

// Every space's object -> slot map and the joint span: what a port and a binding resolve against.
struct ObjectSlots {
    Vector<AddressSpaceSlots> spaces;
    TransformLayout transformLayout;

    ObjectSlots(MemoryResource* memRes, const Configuration& config) :
        spaces{memRes},
        transformLayout{config} {
        spaces.reserve(kNumAddressSpaces);
        for (std::size_t i = 0ul; i < kNumAddressSpaces; ++i) {
            spaces.emplace_back(memRes, static_cast<AddressSpace>(i) == AddressSpace::Intermediate);
        }
    }

    // `page` is AddressSpaceSlots::entryOf's `last`, of one space's span.
    Slot slotOf(AddressSpace addressSpace, PersistentId object, const SlotPage** page = nullptr) const {
        return spanOf(addressSpace, object, page).first;
    }

    // The slots [first, last) of `object`; both kInvalidSlot for an object the map does not hold.
    SlotRange spanOf(AddressSpace addressSpace, PersistentId object, const SlotPage** page = nullptr) const {
        if (spaceIndex(addressSpace) >= kNumAddressSpaces) {
            return SlotRange{addressSpace, kInvalidSlot, kInvalidSlot};
        }
        const AddressSpaceSlots& slots = spaces[spaceIndex(addressSpace)];
        const std::size_t entry = slots.entryOf(object, page);
        const Slot first = (entry == kNoEntry) ? kInvalidSlot : slots.slots[entry];
        if (first == kInvalidSlot) {
            return SlotRange{addressSpace, kInvalidSlot, kInvalidSlot};
        }
        return SlotRange{addressSpace, first, static_cast<Slot>(first + widthOf(addressSpace, entry))};
    }

    // The number of slots of the object at `entry` of `addressSpace`'s map: a joint's the Transform stride.
    Slot widthOf(AddressSpace addressSpace, std::size_t entry) const {
        const AddressSpaceSlots& slots = spaces[spaceIndex(addressSpace)];
        return (addressSpace == AddressSpace::Transform) ? transformLayout.stride
               : slots.widthed                           ? slots.widths[entry]
                                                         : Slot{1u};
    }

    // The cook's reverse of spanOf, a scan of the space's pages: the object whose span holds `slot`; a null id where none
    // holds it.
    PersistentId objectAt(AddressSpace addressSpace, Slot slot) const {
        if (spaceIndex(addressSpace) >= kNumAddressSpaces) {
            return PersistentId{};
        }
        const AddressSpaceSlots& slots = spaces[spaceIndex(addressSpace)];
        for (const SlotPage& page : slots.pages) {
            for (std::size_t entry = 0ul; entry < page.length; ++entry) {
                const Slot first = slots.slots[page.first + entry];
                if ((first == kInvalidSlot) || (slot < first)) {
                    continue;
                }
                if (slot - first < widthOf(addressSpace, page.first + entry)) {
                    return PersistentId::make(page.key.databaseId(),
                                              page.key.assetId(),
                                              page.key.fragmentId(),
                                              page.key.objectType(),
                                              static_cast<std::uint32_t>(page.key.ordinal() + entry));
                }
            }
        }
        return PersistentId{};
    }

    // First Transform slot of a joint, kInvalidSlot for a joint the map does not hold.
    Slot jointBase(PersistentId joint, const SlotPage** page = nullptr) const {
        return spaces[spaceIndex(AddressSpace::Transform)].slotOf(joint, page);
    }

    Slot slotOf(PersistentId joint, JointAttribute attribute) const {
        const Slot base = jointBase(joint);
        if (base == kInvalidSlot) {
            return kInvalidSlot;
        }
        const Slot offset = transformLayout.attributeOffset(attribute);
        return (offset == kInvalidSlot) ? kInvalidSlot : static_cast<Slot>(base + offset);
    }

    void copy(const ObjectSlots& from) {
        transformLayout = from.transformLayout;
        for (std::size_t s = 0ul; s < kNumAddressSpaces; ++s) {
            spaces[s].copy(from.spaces[s]);
        }
    }
};

// The rig's published address spaces: what reserve assigns and every PersistentId lookup reads.
// The first rig generation is 1; 0 marks a binding or instance no rig has bound.
struct SlotTables {
    Generation generation;
    Vector<SlotBase> bases;
    ObjectSlots slots;
    // Per space: the slots assigned.
    Slot lengths[kNumAddressSpaces];
    // Per Transform slot: the authored neutral its deltas are from, the other spaces having none.
    Vector<float> neutralTransforms;

    SlotTables(MemoryResource* memRes, const Configuration& config) :
        generation{1u},
        bases{memRes},
        slots{memRes, config},
        lengths{},
        neutralTransforms{memRes} {
    }

    // Whether a slot of `space` starts at, and is reset to, 1: full weight in Mask, the identity's W at a quaternion
    // rotation's W. A joint table is assigned whole at the stride, so a Transform slot's place in its joint is its
    // remainder by the stride.
    bool neutralIsOne(AddressSpace space, Slot slot) const {
        return (space == AddressSpace::Mask) ||
               ((space == AddressSpace::Transform) && placeNeutralIsOne(static_cast<Slot>(slot % slots.transformLayout.stride)));
    }

    bool placeNeutralIsOne(Slot place) const {
        return slots.transformLayout.attributes[place] == JointAttribute::QuaternionW;
    }

    // The one place of a joint whose neutral is 1, the stride where none. Place 0's neutral is 0: Transform's
    // neutral at place 0 is the one its other places share.
    Slot onePlace() const {
        const Slot jointStride = slots.transformLayout.stride;
        assert((jointStride == 0u) || !placeNeutralIsOne(Slot{0u}));
        Slot found = 0u;
        while ((found < jointStride) && !placeNeutralIsOne(found)) {
            ++found;
        }
        for (Slot place = static_cast<Slot>(found + 1u); place < jointStride; ++place) {
            assert(!placeNeutralIsOne(place));
        }
        return found;
    }

    // Storage in the per-slot table for `needed[Transform]` more slots, which the caller found to fit: a table grown
    // as its slots are assigned keeps what its last growth allocated.
    void preallocate(const std::uint64_t* needed) {
        const std::size_t s = spaceIndex(AddressSpace::Transform);
        neutralTransforms.reserve(lengths[s] + static_cast<std::size_t>(needed[s]));
    }
};

struct Binding::Impl {
    MemoryResource* memRes;
    AddressSpace space;
    Vector<Slot> slotList;
    Generation boundGeneration;

    explicit Impl(MemoryResource* memRes_) :
        memRes{memRes_},
        space{AddressSpace::Control},
        slotList{memRes_},
        boundGeneration{} {
    }
};

// A stated `after` and the declared Transform slots it holds for, [first, last) of the chunk's read or
// write list.
struct StatedAfter {
    std::uint32_t first;
    std::uint32_t last;
    After after;
};

// Calls `visit` with the slots [from, to) of `list` in order, its form tested once, not at every slot; stops at the
// first call that answers false. Whether none did.
template<typename TVisit>
bool visitSlots(const SlotList& list, std::size_t from, std::size_t to, const TVisit& visit) {
    const Slot* const table = list.table();
    if (table != nullptr) {
        // By pointer: an index into `table` keeps the table's address live beside it, spilled in a loop of many locals.
        for (const Slot* entry = table + from; entry < table + to; ++entry) {
            if (!visit(*entry)) {
                return false;
            }
        }
        return true;
    }
    Slot slot = (from < to) ? list[from] : Slot{};
    for (std::size_t i = from; i < to; ++i, ++slot) {
        if (!visit(slot)) {
            return false;
        }
    }
    return true;
}

// One declared list of a chunk, read or written in `space`: the slots [first, first + length) of its unit's, or, once
// committed and `consecutive`, the slots first, first + 1, ... themselves, which its unit's table then lists none of; a
// list past `kPortListCeiling` slots is its module's misdeclaration.
struct PortSpan {
    std::uint32_t first;
    std::uint16_t length;
    AddressSpace space;
    bool write : 1;
    bool consecutive : 1;

    SlotList slotsIn(const Slot* table) const {
        return consecutive ? SlotList::spanOf(static_cast<Slot>(first), length) : SlotList{table + first, length};
    }
};

static_assert(sizeof(PortSpan) == 8u, "a list's form takes no byte of its record");

constexpr std::size_t kPortListCeiling = std::numeric_limits<decltype(PortSpan::length)>::max();

// A chunk's stated LODs are held in 16 bits: `Ports::configure` takes none past its compile's span, which the rig holds
// to the declared number of LODs (`ResidentUnits::setsRefused`), at most dna3::kMaxNumLODs.
static_assert(dna3::kMaxNumLODs <= std::numeric_limits<std::uint16_t>::max(), "a chunk's stated LODs are held in 16 bits");

inline std::uint16_t heldLOD(std::uint32_t lod) {
    assert(lod <= dna3::kMaxNumLODs);
    return static_cast<std::uint16_t>(lod);
}

// One chunk as declared, in its unit's arrays: its lists, the `readPorts + writePorts` spans from `portsFirst`, once
// committed its read lists by space then its write lists by space, none empty; the `after` its Transform declarations
// stated; and its ChunkConfig, `lods` empty until it is configured.
struct ChunkPorts {
    std::uint32_t portsFirst;
    std::uint32_t readsAfterFirst;
    std::uint32_t writesAfterFirst;
    std::uint32_t size;
    std::uint16_t numReadsAfter;
    std::uint16_t numWritesAfter;
    std::uint16_t lodsFirst;
    std::uint16_t lodsLast;
    std::uint8_t readPorts;
    std::uint8_t writePorts;
    StorePolicy store;
    ChunkType type;

    dna3::LODRange lods() const {
        return dna3::LODRange{lodsFirst, lodsLast};
    }

    std::uint32_t ports() const {
        return static_cast<std::uint32_t>(readPorts) + writePorts;
    }
};

// Everything one unit declared: its chunks, and their lists in one array each. A chunk's spans, and its stated
// afters of a side, lie end to end; a declared list is one span of `slots`. A declaration that would break either moves
// what it extends to the array's end, and `commit` packs the arrays in chunk order, reads by space then writes
// by space, slots in declaration order, a list of consecutive slots as its span alone (`PortSpan::consecutive`): the
// spans a step's `reads` and `writes` form their views from. It packs into
// new arrays and frees the declared ones, once a compile (`Ports::commit`), and no declaration follows it: the views a
// unit takes of the arrays then stand as long as the unit does.
struct UnitPorts {
    Vector<ChunkPorts> chunks;
    Vector<PortSpan> spans;
    Vector<Slot> slots;
    Vector<StatedAfter> readsAfter;
    Vector<StatedAfter> writesAfter;

    explicit UnitPorts(MemoryResource* memRes) :
        chunks{memRes},
        spans{memRes},
        slots{memRes},
        readsAfter{memRes},
        writesAfter{memRes} {
    }

    // A step's lists and a unit's views point into `spans` and `slots`: a move hands the arrays over whole, as a swap
    // does between two on one resource; a copy or an assignment would leave them on another object's.
    UnitPorts(UnitPorts&&) = default;
    UnitPorts(const UnitPorts&) = delete;
    UnitPorts& operator=(const UnitPorts&) = delete;
    UnitPorts& operator=(UnitPorts&&) = delete;

    void swap(UnitPorts& other) {
        assert(slots.get_allocator() == other.slots.get_allocator());
        chunks.swap(other.chunks);
        spans.swap(other.spans);
        slots.swap(other.slots);
        readsAfter.swap(other.readsAfter);
        writesAfter.swap(other.writesAfter);
    }

    // The chunk's list of (space, write), declared or committed, null where it has none.
    const PortSpan* spanOf(std::uint32_t chunk, AddressSpace space, bool write) const {
        const ChunkPorts& ports = chunks[chunk];
        for (std::uint32_t i = 0u; i < ports.ports(); ++i) {
            const PortSpan& span = spans[ports.portsFirst + i];
            if ((span.space == space) && (span.write == write)) {
                return &span;
            }
        }
        return nullptr;
    }

    SlotList declared(std::uint32_t chunk, AddressSpace space, bool write) const {
        const PortSpan* span = spanOf(chunk, space, write);
        return (span == nullptr) ? SlotList{} : span->slotsIn(slots.data());
    }

    // Whether every chunk is configured: a configured one states a LOD (`Ports::configure`).
    bool configured() const {
        return std::all_of(chunks.begin(), chunks.end(), [](const ChunkPorts& ports) {
            return ports.lodsFirst <= ports.lodsLast;
        });
    }

    // The chunk, made unconfigured where it is the next one; `chunk` is at most one past the last.
    ChunkPorts& chunkAt(std::uint32_t chunk) {
        if (chunk == chunks.size()) {
            const ChunkConfig config{dna3::kNoLOD};
            chunks.push_back(ChunkPorts{static_cast<std::uint32_t>(spans.size()),
                                        static_cast<std::uint32_t>(readsAfter.size()),
                                        static_cast<std::uint32_t>(writesAfter.size()),
                                        config.size,
                                        0u,
                                        0u,
                                        heldLOD(config.lods.first),
                                        heldLOD(config.lods.last),
                                        0u,
                                        0u,
                                        config.store,
                                        config.type});
        }
        return chunks[chunk];
    }

    void configure(std::uint32_t chunk, const ChunkConfig& config) {
        ChunkPorts& ports = chunkAt(chunk);
        ports.size = config.size;
        ports.lodsFirst = heldLOD(config.lods.first);
        ports.lodsLast = heldLOD(config.lods.last);
        ports.store = config.store;
        ports.type = config.type;
    }

    // Whether a list is kept as its span, whose `first` is its first slot and no place in `slots`: a declaration or a
    // commit, which read a list at `slots.data() + first`, behind one reads out of the table.
    bool holdsSpans() const {
        return std::any_of(spans.begin(), spans.end(), [](const PortSpan& span) { return span.consecutive; });
    }

    // Appends `declared` to the chunk's list of (space, write). The place of the first appended slot in that list.
    std::uint32_t declare(std::uint32_t chunk, AddressSpace space, bool write, const Vector<Slot>& declared) {
        assert(!holdsSpans());
        ChunkPorts& ports = chunkAt(chunk);
        const std::uint32_t declaredPorts = ports.ports();
        std::size_t at = spans.size();
        for (std::uint32_t i = 0u; i < declaredPorts; ++i) {
            const PortSpan& span = spans[ports.portsFirst + i];
            if ((span.space == space) && (span.write == write)) {
                at = ports.portsFirst + i;
            }
        }
        if (at == spans.size()) {
            if (static_cast<std::size_t>(ports.portsFirst) + declaredPorts != spans.size()) {
                const auto first = static_cast<std::uint32_t>(spans.size());
                spans.resize(spans.size() + declaredPorts);
                std::copy(spans.data() + ports.portsFirst, spans.data() + ports.portsFirst + declaredPorts, spans.data() + first);
                ports.portsFirst = first;
                at = spans.size();
            }
            spans.push_back(PortSpan{static_cast<std::uint32_t>(slots.size()), 0u, space, write, false});
            // A chunk declares one list a (space, side): a side's count is at most kNumAddressSpaces.
            ++(write ? ports.writePorts : ports.readPorts);
        }
        PortSpan& span = spans[at];
        if (static_cast<std::size_t>(span.first) + span.length != slots.size()) {
            const auto first = static_cast<std::uint32_t>(slots.size());
            slots.resize(slots.size() + span.length);
            std::copy(slots.data() + span.first, slots.data() + span.first + span.length, slots.data() + first);
            span.first = first;
        }
        const std::uint32_t place = span.length;
        slots.insert(slots.end(), declared.begin(), declared.end());
        span.length = static_cast<std::uint16_t>(span.length + declared.size());
        return place;
    }

    // States `after` of the slots [first, last) of the chunk's Transform list of a side.
    void state(std::uint32_t chunk, bool write, std::uint32_t first, std::uint32_t last, const After& after) {
        ChunkPorts& ports = chunks[chunk];
        Vector<StatedAfter>& afters = write ? writesAfter : readsAfter;
        std::uint32_t& afterFirst = write ? ports.writesAfterFirst : ports.readsAfterFirst;
        std::uint16_t& numAfter = write ? ports.numWritesAfter : ports.numReadsAfter;
        if (static_cast<std::size_t>(afterFirst) + numAfter != afters.size()) {
            const auto moved = static_cast<std::uint32_t>(afters.size());
            afters.resize(afters.size() + numAfter);
            std::copy(afters.data() + afterFirst, afters.data() + afterFirst + numAfter, afters.data() + moved);
            afterFirst = moved;
        }
        afters.push_back(StatedAfter{first, last, after});
        ++numAfter;
    }

    void commit() {
        assert(!holdsSpans());
        MemoryResource* memRes = chunks.get_allocator().getMemoryResource();
        std::size_t numSlots = 0ul;
        std::size_t numSpans = 0ul;
        std::size_t readsAfterTotal = 0ul;
        std::size_t writesAfterTotal = 0ul;
        for (const ChunkPorts& ports : chunks) {
            numSpans += ports.ports();
            readsAfterTotal += ports.numReadsAfter;
            writesAfterTotal += ports.numWritesAfter;
            for (std::uint32_t i = 0u; i < ports.ports(); ++i) {
                // Marked once, read by the packing below; a declared span's `first` stays its place in `slots`.
                PortSpan& span = spans[ports.portsFirst + i];
                span.consecutive = consecutive(slots.data() + span.first, span.length);
                numSlots += span.consecutive ? 0ul : span.length;
            }
        }
        Vector<Slot> packedSlots{memRes};
        Vector<StatedAfter> packedReadsAfter{memRes};
        Vector<StatedAfter> packedWritesAfter{memRes};
        Vector<ChunkPorts> packedChunks{memRes};
        Vector<PortSpan> packedSpans{memRes};
        packedSlots.reserve(numSlots);
        packedReadsAfter.reserve(readsAfterTotal);
        packedWritesAfter.reserve(writesAfterTotal);
        packedChunks.reserve(chunks.size());
        packedSpans.reserve(numSpans);
        for (const ChunkPorts& declaredChunk : chunks) {
            ChunkPorts ports = declaredChunk;
            const auto spansFirst = static_cast<std::uint32_t>(packedSpans.size());
            PortSpan* const first = spans.data() + ports.portsFirst;
            PortSpan* const end = first + ports.ports();
            std::sort(first, end, [](const PortSpan& a, const PortSpan& b) {
                return (a.write != b.write) ? b.write : (spaceIndex(a.space) < spaceIndex(b.space));
            });
            ports.readPorts = 0u;
            ports.writePorts = 0u;
            for (const PortSpan* span = first; span != end; ++span) {
                if (span->length == 0u) {
                    continue;
                }
                const Slot* const declaredFirst = slots.data() + span->first;
                const Slot* const declaredEnd = declaredFirst + span->length;
                if (span->consecutive) {
                    packedSpans.push_back(PortSpan{*declaredFirst, span->length, span->space, span->write, true});
                } else {
                    packedSpans.push_back(
                        PortSpan{static_cast<std::uint32_t>(packedSlots.size()), span->length, span->space, span->write, false});
                    packedSlots.insert(packedSlots.end(), declaredFirst, declaredEnd);
                }
                ++(span->write ? ports.writePorts : ports.readPorts);
            }
            ports.portsFirst = spansFirst;
            const auto readsFirst = static_cast<std::uint32_t>(packedReadsAfter.size());
            packedReadsAfter.insert(packedReadsAfter.end(),
                                    readsAfter.data() + ports.readsAfterFirst,
                                    readsAfter.data() + ports.readsAfterFirst + ports.numReadsAfter);
            ports.readsAfterFirst = readsFirst;
            const auto writesFirst = static_cast<std::uint32_t>(packedWritesAfter.size());
            packedWritesAfter.insert(packedWritesAfter.end(),
                                     writesAfter.data() + ports.writesAfterFirst,
                                     writesAfter.data() + ports.writesAfterFirst + ports.numWritesAfter);
            ports.writesAfterFirst = writesFirst;
            packedChunks.push_back(ports);
        }
        slots.swap(packedSlots);
        readsAfter.swap(packedReadsAfter);
        writesAfter.swap(packedWritesAfter);
        chunks.swap(packedChunks);
        spans.swap(packedSpans);
    }

    static bool consecutive(const Slot* first, std::size_t length) {
        for (std::size_t i = 1ul; i < length; ++i) {
            if (std::uint32_t{first[i]} != std::uint32_t{first[i - 1ul]} + 1u) {
                return false;
            }
        }
        return true;
    }

    // Once committed.
    PortLists readLists(std::uint32_t chunk) const {
        return PortLists{spans.data() + chunks[chunk].portsFirst, slots.data(), chunks[chunk].readPorts};
    }

    PortLists writeLists(std::uint32_t chunk) const {
        return PortLists{spans.data() + chunks[chunk].portsFirst + chunks[chunk].readPorts,
                         slots.data(),
                         chunks[chunk].writePorts};
    }

    SlotList reads(std::uint32_t chunk, std::size_t space) const {
        return listIn(spans.data() + chunks[chunk].portsFirst, chunks[chunk].readPorts, space);
    }

    SlotList writes(std::uint32_t chunk, std::size_t space) const {
        return listIn(spans.data() + chunks[chunk].portsFirst + chunks[chunk].readPorts, chunks[chunk].writePorts, space);
    }

    // Off the spans themselves: the link asks a step's lists a space at a time, and forms no view of a list it passes.
    SlotList listIn(const PortSpan* first, std::size_t numLists, std::size_t space) const {
        for (const PortSpan* span = first; span != first + numLists; ++span) {
            if (spaceIndex(span->space) == space) {
                return span->slotsIn(slots.data());
            }
        }
        return {};
    }

    ConstArrayView<StatedAfter> readsAfterOf(std::uint32_t chunk) const {
        return ConstArrayView<StatedAfter>{readsAfter.data() + chunks[chunk].readsAfterFirst, chunks[chunk].numReadsAfter};
    }

    ConstArrayView<StatedAfter> writesAfterOf(std::uint32_t chunk) const {
        return ConstArrayView<StatedAfter>{writesAfter.data() + chunks[chunk].writesAfterFirst, chunks[chunk].numWritesAfter};
    }
};

// What a pending table is read against: the slot bases, the fragment, its resident units and the LOD map the rig holds of it.
struct TableListing {
    const Vector<SlotBase>& bases;
    FragmentKey fragment;
    const ResidentUnits& loaded;
    impl::FragmentLODMap lods;

    TableListing& operator=(const TableListing&) = delete;
};

// Whether `at`'s fragment lists at chunk `chunk`, whose stated set holds a LOD and which the rig holds (layoutLodOf), an id
// table, loaded or not, that has no slot base among `at`'s bases or whose base's objects are not assigned.
bool tablePending(const TableListing& at, std::uint32_t chunk);

// One compile's or dump's own state, on its stack so that `Ports::Impl`, on the unit's resource, holds one pointer for
// it and the unit's resource holds none of it: the reservation's object slots and slot bases as the compile reads them,
// `ceilings` one past the highest slot the bases reach in each space; `shownPending`, the reservation's, null at a dump,
// which asks none; `fragment`, `loaded`, `set` and `lods`, the compiled unit's fragment, its resident units, its chunk's
// stated set, none for a Singleton unit, and the fragment's LOD map, a compile's reservation's: a wait is decided by them,
// `lods` read there alone, and the compile is told the span of `set` (`CompilationMetadata::lods`); `committed`, which holds
// from the ask's `commit` on; `listedStatus`, the status the fragment's listing of the unit's module takes under the rig, Ok
// at a dump: a restore reads it where its compiled form is adapted; and `source`, a dump's fragment the rig's units were
// made of, which the fragment written may be a twin of, null in a compile.
struct CompileFrame {
    const ObjectSlots* slots;
    const Vector<SlotBase>* bases;
    Slot ceilings[kNumAddressSpaces];
    const Vector<FragmentKey>* shownPending;
    FragmentKey fragment;
    const ResidentUnits* loaded;
    dna3::LODSet set;
    impl::FragmentLODMap lods;
    bool committed;
    CompilationStatus listedStatus;
    const Fragment* source;

    // Whether an unassigned object of `of` makes the compiled unit wait, never where `shownPending` is null: `of` is
    // listed in `shownPending`, or is `fragment` itself, pending (`tablePending` over `bases`, the state
    // the reserve read) at a chunk whose stated set holds every LOD the unit's chunk states.
    bool awaits(FragmentKey of) const;

    // Whether a table of `fragment` at chunk `chunk` with no slot base makes the compiled unit wait, never where `loaded` is
    // null: the rig holds the chunk (layoutLodOf), so the table is laid out once reserved; one it never lays out is refused.
    bool awaitsTable(std::uint32_t chunk) const;
};

// `frame` is null where neither a compile nor a dump made the ports, which then declare nothing; `resolved` holds the declaration
// in flight until a chunk takes it; `unresolved` is the object the last declaration by ids did not find, null where it found
// every one or refused for another cause; `context` is the compile's, whose unit id is the compilation's chunk.
struct Ports::Impl {
    CompileFrame* frame;
    UnitPorts ports;
    Vector<Slot> resolved;
    PersistentId unresolved;
    const CompileContext* context;
    // A published unit's declarations a dump reads through this, which then declares nothing; null in a compile.
    const UnitPorts* published;

    explicit Impl(MemoryResource* memRes_) :
        frame{nullptr},
        ports{memRes_},
        resolved{memRes_},
        unresolved{},
        context{nullptr},
        published{nullptr} {
    }

    // Whether a declaration may be made: none in a dump, none behind `commit`, whose packed lists a unit's views point
    // into. A declaration refused here leaves no object unresolved.
    bool declarable() {
        if ((frame == nullptr) || (published != nullptr) || frame->committed) {
            unresolved = PersistentId{};
            return false;
        }
        return true;
    }

    const ObjectSlots* objectSlots() const {
        return ((frame != nullptr) && (published == nullptr)) ? frame->slots : nullptr;
    }

    const UnitPorts& declarations() const {
        return (published != nullptr) ? *published : ports;
    }

    // The declaration of slots `Ports::read` and `Ports::write` take whole: bounded by `frame`, refused whole.
    Result declareSlots(std::uint32_t chunk, AddressSpace addressSpace, bool write, ConstArrayView<Slot> declared, After after);
};

// The compiled-unit walker's reach into a compile's or a dump's Ports.
struct PortsAccess {
    static const CompileFrame* frame(const Ports& ports) {
        return ports.pImpl->frame;
    }

    static const CompileContext* context(const Ports& ports) {
        return ports.pImpl->context;
    }

    static const Fragment* source(const Ports& ports) {
        return (ports.pImpl->frame != nullptr) ? ports.pImpl->frame->source : nullptr;
    }
};

// One module's compiled unit with its committed ports, from a compile that kept it until the amend hands both to the
// plan or the compilation discards them, on the compilation's resource: `unit` is null where the compilation holds none, the
// ports then empty. `computeModule` made the unit and destroys it: the compilation has no rig at hand where it is destroyed, or
// compiled by another rig, holding one.
struct CompiledUnit {
    const ComputeModule* computeModule;
    ComputeUnit* unit;
    UnitPorts ports;
};

// What a compile made of one id of its call, `identity`: `result` is that id's verdict; `listed` whether an amend lists
// the unit, as the reservation's entry told the compile; `unit` holds the unit a compile answering Ok made, none where the module
// left none or the id was refused; `representation` and `status` are what the compile states of it
// (`Compilation::representation`, `Compilation::status`); `singletonLacks` whether the module refused the chunk's compile from
// source stating that its module's Singleton unit lacks what the chunk names (`ComputeModule::compile`).
struct CompilationEntry {
    CompilationId identity;
    Result result;
    bool listed;
    UnitRepresentation representation;
    CompilationStatus status;
    bool singletonLacks;
    CompiledUnit unit;

    CompilationEntry(CompilationId identity_, bool listed_, MemoryResource* memRes) :
        identity{identity_},
        result{},
        listed{listed_},
        representation{UnitRepresentation::Source},
        status{CompilationStatus::Ok},
        singletonLacks{false},
        unit{nullptr, nullptr, UnitPorts{memRes}} {
    }
};

// `reserved` names the tables of the rig whose compile filled it, null while it holds none; `entries` holds one entry an id
// of that compile's call, in its order. An amend empties it and keeps its capacity. `forced`: the ids `force` named, each
// once, kept for its life.
struct Compilation::Impl {
    MemoryResource* memRes;
    const SlotTables* reserved;
    Vector<CompilationEntry> entries;
    Vector<CompilationId> forced;

    explicit Impl(MemoryResource* memRes_) :
        memRes{memRes_},
        reserved{nullptr},
        entries{memRes_},
        forced{memRes_} {
    }

    bool forces(CompilationId id) const {
        return std::find(forced.begin(), forced.end(), id) != forced.end();
    }

    ~Impl() {
        for (CompilationEntry& entry : entries) {
            if (entry.unit.unit != nullptr) {
                entry.unit.computeModule->destroyUnit(entry.unit.unit, memRes);
            }
        }
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
};

// The rig's published units of one fragment, at [module * (span + 1) + chunk], a module's Singleton unit at column
// `span`, null where it holds none; `representations` parallels `units`: what the compilation that made each unit
// stated of it (`CompilationEntry::representation`), Source where it holds none.
struct PublishedUnits {
    ConstArrayView<const ComputeUnit*> units;
    ConstArrayView<UnitRepresentation> representations;
    std::uint32_t span;

    // Those of module `moduleIndex`, `instance` (CompileContext's); none for a module past the snapshot.
    ModuleUnits of(std::uint32_t moduleIndex, const ModuleInstance& instance) const {
        const std::size_t at = (static_cast<std::size_t>(moduleIndex) + 1u) * (std::size_t{span} + 1u) - 1u;
        const bool held = holds(moduleIndex);
        return ModuleUnits{instance.unitType,
                           instance.singletonUnitType,
                           chunksOf(moduleIndex),
                           held ? units[at] : nullptr,
                           (held && (at < representations.size())) ? representations[at] : UnitRepresentation::Source};
    }

private:
    ConstArrayView<const ComputeUnit*> chunksOf(std::uint32_t moduleIndex) const {
        const std::size_t first = static_cast<std::size_t>(moduleIndex) * (std::size_t{span} + 1u);
        return holds(moduleIndex) ? ConstArrayView<const ComputeUnit*>{units.data() + first, span}
                                  : ConstArrayView<const ComputeUnit*>{};
    }

    bool holds(std::uint32_t moduleIndex) const {
        const std::size_t width = std::size_t{span} + 1u;
        return ((static_cast<std::size_t>(moduleIndex) * width) + width) <= units.size();
    }
};

// The picture a reserve takes of the rig's published units of one fragment, and a compile call writes its Singleton
// units into, laid as PublishedUnits lays them.
struct PublishedPicture {
    Vector<const ComputeUnit*> units;
    Vector<UnitRepresentation> representations;

    explicit PublishedPicture(MemoryResource* memRes) :
        units{memRes},
        representations{memRes} {
    }

    PublishedPicture(const PublishedPicture& source, MemoryResource* memRes) :
        units{source.units, memRes},
        representations{source.representations, memRes} {
    }

    PublishedUnits view(std::uint32_t span) const {
        return PublishedUnits{ConstArrayView<const ComputeUnit*>{units},
                              ConstArrayView<UnitRepresentation>{representations},
                              span};
    }

    // `length` places, each null and Source.
    void reset(std::size_t length) {
        units.assign(length, nullptr);
        representations.assign(length, UnitRepresentation::Source);
    }
};

// What a reserve found of one id it was handed: `numLODs`, its compile's `CompilationMetadata::numLODs`; `listed` whether an
// amend lists the unit: it does not stand Absent.
struct ReservedUnit {
    std::uint32_t numLODs;
    bool listed;
};

// `rig` names the rig whose reserve filled it, null while it holds none: the rig and not, as a compilation's `reserved`,
// its tables, for the destroy to discard the reservation there; `fragment` is the object
// that reserve read, a token a compile compares with the one it is handed, never dereferenced; `shownPending` lists
// the other fragments of its asset that may still bring the rig objects, as the call that last read each found, each stood for
// whole: an object of one, unassigned, waits; `units` parallels `ids`. `slots` and `bases` are the one picture of the rig's
// tables every compile of the reservation resolves against. `published` holds, as PublishedUnits lays them, the rig's
// published units of the fragment at the reserve, null where it held none: the picture a compile call starts from.
// `publishedSpan` covers every chunk id a unit of the fragment can be published at: the chunks its stated sets name at the
// reserve. `lods` is the LOD map the rig held of the fragment at the reserve, the one a compile of it reads: no reserve into
// another reservation, which may run beside that compile, writes it, and the member cells it points at are written by the
// create alone. `fragmentIndex` is the rig's entry the opening is counted at; a reservation is open while `rig` is not null.
// Only a reserve and `discard` write any of it, so compiles over one reservation share no byte they write.
struct Reservation::Impl {
    MemoryResource* memRes;
    RigLogic::Impl* rig;
    const Fragment* fragment;
    Vector<FragmentKey> shownPending;
    ObjectSlots slots;
    Vector<SlotBase> bases;
    Vector<CompilationId> ids;
    Vector<ReservedUnit> units;
    PublishedPicture published;
    std::uint32_t publishedSpan;
    impl::FragmentLODMap lods;
    std::uint32_t fragmentIndex;

    explicit Impl(MemoryResource* memRes_) :
        memRes{memRes_},
        rig{nullptr},
        fragment{nullptr},
        shownPending{memRes_},
        slots{memRes_, Configuration{}},
        bases{memRes_},
        ids{memRes_},
        units{memRes_},
        published{memRes_},
        publishedSpan{},
        lods{},
        fragmentIndex{} {
    }

    // Discards the reservation where it is open.
    ~Impl();

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    // The entry of `id`, `ids.size()` where it holds none.
    std::size_t entryOf(CompilationId id) const {
        return static_cast<std::size_t>(std::find(ids.begin(), ids.end(), id) - ids.begin());
    }
};

}  // namespace rl5
