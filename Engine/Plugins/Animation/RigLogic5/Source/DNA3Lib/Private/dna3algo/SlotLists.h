// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "dna3algo/Common.h"

#include <n2io/Macros.h>
#include <n2io/TypeDefs.h>

#include <arrayview/ArrayView.h>

#include <algorithm>
#include <cassert>
#include <cstddef>

namespace dna3algo {
namespace impl {

N2IO_IGNORE_USELESS_CAST_PUSH

// A list of slots of one table per slot of another, each list ascending
// and each value in it once, however often it was added.
class SlotLists {
public:
    explicit SlotLists(const pma::PolyAllocator<char>& alloc) :
        pairs_{impl::makeVec<Pair>(alloc)},
        starts_{impl::makeVec<std::size_t>(alloc)},
        values_{impl::makeVec<n2io::LengthType>(alloc)} {
    }

    void add(n2io::LengthType slot, n2io::LengthType value) {
        pairs_.push_back(Pair{slot, value});
    }

    // Lays the added entries out by slot, over `numSlots` slots, and
    // releases them: called once, after the last add.
    void settle(n2io::LengthType numSlots) {
        assert(starts_.empty());
        // starts_[s + 1] counts slot s's entries, then, summed, ends them;
        // placed from the back, each end steps down to its slot's first.
        starts_.assign(static_cast<std::size_t>(numSlots) + 1u, 0u);
        for (const Pair& pair : pairs_) {
            ++starts_[static_cast<std::size_t>(pair.slot) + 1u];
        }
        for (std::size_t s = 1; s < starts_.size(); ++s) {
            starts_[s] += starts_[s - 1u];
        }
        values_.resize(pairs_.size());
        for (auto pair = pairs_.rbegin(); pair != pairs_.rend(); ++pair) {
            values_[--starts_[static_cast<std::size_t>(pair->slot) + 1u]] = pair->value;
        }
        std::copy(starts_.begin() + 1, starts_.end(), starts_.begin());
        starts_.back() = values_.size();
        pma::Vector<Pair>{pairs_.get_allocator()}.swap(pairs_);
        // A list of one entry or none is laid out already.
        std::size_t kept = 0u;
        for (std::size_t s = 0; s + 1u < starts_.size(); ++s) {
            const auto first = values_.begin() + static_cast<std::ptrdiff_t>(starts_[s]);
            auto last = values_.begin() + static_cast<std::ptrdiff_t>(starts_[s + 1u]);
            const auto into = values_.begin() + static_cast<std::ptrdiff_t>(kept);
            starts_[s] = kept;
            if (last - first > 1) {
                std::sort(first, last);
                last = std::unique(first, last);
            }
            if (into != first) {
                std::copy(first, last, into);
            }
            kept += static_cast<std::size_t>(last - first);
        }
        starts_.back() = kept;
        values_.resize(kept);
    }

    // The slots settled.
    n2io::LengthType length() const {
        return static_cast<n2io::LengthType>(starts_.size() - 1u);
    }

    // Every list, slot after slot.
    av::ConstArrayView<n2io::LengthType> values() const {
        return {values_.data(), values_.size()};
    }

    av::ConstArrayView<n2io::LengthType> of(n2io::LengthType slot) const {
        const std::size_t first = starts_[static_cast<std::size_t>(slot)];
        return {values_.data() + first, starts_[static_cast<std::size_t>(slot) + 1u] - first};
    }

private:
    struct Pair {
        n2io::LengthType slot;
        n2io::LengthType value;
    };

    pma::Vector<Pair> pairs_;
    pma::Vector<std::size_t> starts_;
    pma::Vector<n2io::LengthType> values_;
};

N2IO_IGNORE_USELESS_CAST_POP

}  // namespace impl
}  // namespace dna3algo
