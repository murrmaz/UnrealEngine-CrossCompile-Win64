// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "dna3algo/ContainmentIndex.h"

#include <algorithm>
#include <cstddef>

namespace dna3algo {
namespace impl {

N2IO_IGNORE_USELESS_CAST_PUSH

ContainmentIndex::ContainmentIndex(const pma::PolyAllocator<char>& alloc) :
    alloc_{alloc},
    sets_{nullptr},
    byLength{alloc},
    rarest{alloc},
    numContainmentSteps_{0u} {
}

void ContainmentIndex::settle(const SlotLists& sets, n2io::LengthType numMembers) {
    sets_ = &sets;
    collectRarest(collectByLength(numMembers), numMembers);
}

// Lays byLength out; returns the number of sets holding each member.
pma::Vector<n2io::LengthType> ContainmentIndex::collectByLength(n2io::LengthType numMembers) {
    auto numHolders = makeVec<n2io::LengthType>(alloc_);
    numHolders.assign(static_cast<std::size_t>(numMembers), 0u);
    std::size_t maxLength = 0u;
    for (n2io::LengthType set = 0; set < sets_->length(); ++set) {
        const auto members = sets_->of(set);
        for (const n2io::LengthType member : members) {
            ++numHolders[static_cast<std::size_t>(member)];
        }
        if (members.size() >= 2u) {
            byLength.add(static_cast<n2io::LengthType>(members.size()), set);
            maxLength = std::max(maxLength, members.size());
        }
    }
    byLength.settle(static_cast<n2io::LengthType>(maxLength + 1u));
    return numHolders;
}

void ContainmentIndex::collectRarest(const pma::Vector<n2io::LengthType>& numHolders, n2io::LengthType numMembers) {
    const auto order = byLength.values();
    for (std::size_t p = 0; p < order.size(); ++p) {
        const auto own = sets_->of(order[p]);
        n2io::LengthType pick = own[0];
        for (const n2io::LengthType member : own) {
            pick = numHolders[static_cast<std::size_t>(member)] < numHolders[static_cast<std::size_t>(pick)] ? member : pick;
        }
        rarest.add(pick, static_cast<n2io::LengthType>(p));
    }
    rarest.settle(numMembers);
}

std::size_t ContainmentIndex::collectCandidates(av::ConstArrayView<n2io::LengthType> members,
                                                pma::Vector<n2io::LengthType>* candidates) {
    const std::size_t offset = candidates->size();
    for (const n2io::LengthType member : members) {
        const auto held = rarest.of(member);
        std::size_t i = 0u;
        while (i < held.size() && sets_->of(setAt(held[i])).size() < members.size()) {
            candidates->push_back(held[i++]);
        }
        numContainmentSteps_ += i < held.size() ? i + 1u : i;
    }
    std::sort(candidates->begin() + static_cast<std::ptrdiff_t>(offset), candidates->end());
    return offset;
}

// One binary search a member of `set`.
bool ContainmentIndex::holdsAll(av::ConstArrayView<n2io::LengthType> members, n2io::LengthType set) {
    const auto theirs = sets_->of(set);
    numContainmentSteps_ += theirs.size();
    return std::all_of(theirs.begin(), theirs.end(), [&members](n2io::LengthType member) {
        return std::binary_search(members.begin(), members.end(), member);
    });
}

N2IO_IGNORE_USELESS_CAST_POP

}  // namespace impl
}  // namespace dna3algo
