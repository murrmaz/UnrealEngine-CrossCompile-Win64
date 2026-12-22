// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "dna3algo/Common.h"
#include "dna3algo/SlotLists.h"

#include <arrayview/ArrayView.h>

#include <n2io/Macros.h>
#include <n2io/TypeDefs.h>

#include <cstddef>

namespace dna3algo {
namespace impl {

N2IO_IGNORE_USELESS_CAST_PUSH

// The sets of two members or more of a settled SlotLists, each listed under
// its rarest member: the one the fewest of its sets hold, the lowest of
// those. A set strictly inside another holds its rarest member, so the sets
// inside one lie among the candidates its own members list. The PSD nesting
// check of dna3algo::validate holds one; the PSD layer walk keeps a search
// of its own, parallel to this one: validation judges the layering apart
// from the walk it would otherwise share a defect with, and one search
// shared by both costs psdLayers about 140 instructions a call, 0.6 to 1.1
// percent on the suite rigs.
class ContainmentIndex {
public:
    explicit ContainmentIndex(const pma::PolyAllocator<char>& alloc);
    // Neither copied nor moved: an owner holding the settled `sets` beside
    // the index would leave the copy reading the original's.
    ContainmentIndex(const ContainmentIndex&) = delete;
    ContainmentIndex& operator=(const ContainmentIndex&) = delete;
    ContainmentIndex(ContainmentIndex&&) = delete;
    ContainmentIndex& operator=(ContainmentIndex&&) = delete;

    // Indexes `sets`, whose members lie below `numMembers`; called once.
    // `sets` outlives the index.
    void settle(const SlotLists& sets, n2io::LengthType numMembers);

    // The set at `position`: the indexed sets laid out ascending in length,
    // then in slot.
    n2io::LengthType setAt(n2io::LengthType position) const {
        return byLength.values()[static_cast<std::size_t>(position)];
    }

    // Appends to `candidates` the positions, ascending, of the indexed sets
    // fewer members long than `members` (ascending, distinct, each below
    // the settled `numMembers`) whose rarest member `members` holds; the
    // offset of the first.
    std::size_t collectCandidates(av::ConstArrayView<n2io::LengthType> members, pma::Vector<n2io::LengthType>* candidates);

    // Whether `members` (ascending) holds every member of `set`.
    bool holdsAll(av::ConstArrayView<n2io::LengthType> members, n2io::LengthType set);

    // What the search has charged: each rarest-list entry it read, the one
    // ending a read included, and all the members of each set it tested,
    // however soon the test failed.
    std::size_t numContainmentSteps() const {
        return numContainmentSteps_;
    }

private:
    pma::Vector<n2io::LengthType> collectByLength(n2io::LengthType numMembers);
    void collectRarest(const pma::Vector<n2io::LengthType>& numHolders, n2io::LengthType numMembers);

    pma::PolyAllocator<char> alloc_;
    const SlotLists* sets_;
    // By length, the indexed sets; by member, the positions, ascending, of
    // those whose rarest member it is.
    SlotLists byLength;
    SlotLists rarest;
    std::size_t numContainmentSteps_;
};

N2IO_IGNORE_USELESS_CAST_POP

}  // namespace impl
}  // namespace dna3algo
