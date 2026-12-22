// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "riglogic5/TypeDefs.h"
#include "riglogic5/riglogic/LinkedChunks.h"
#include "riglogic5/riglogic/Plan.h"
#include "riglogic5/riglogic/StepLists.h"

#include <cstdint>

namespace rl5 {

// One LOD's candidates placed around the Prepare chunks whose reads close a cycle (`orderSteps`): `before` the steps each
// follows as placed and `declared` as the ports declared them; a Prepare chunk `split` follows none of the writers of its
// reads as placed, and is dispatched again wherever a chunk following it reads a slot both read that a writer placed
// behind its latest dispatch writes. `order` and `position` are the order found and each candidate's place in it.
struct SplitPlacement {
    const Vector<PublishedUnit>& units;
    const LinkedChunks& linkedChunks;
    Vector<Candidate>* candidates;
    StepLists<std::uint32_t>* before;
    Vector<std::uint32_t>* order;
    Vector<std::uint32_t>* position;
    StepLists<std::uint32_t> declared;
    Vector<std::uint8_t> split;
};

namespace impl {

// Places in `order` the candidates `before` relates, each once nothing it follows is unplaced, the lowest first of
// those free at once, and each one's place in `position`; a candidate on or behind a cycle keeps `position`'s length.
void placeCandidates(const StepLists<std::uint32_t>& before, Vector<std::uint32_t>* order, Vector<std::uint32_t>* position);

std::uint32_t lowestUnplaced(const Vector<std::uint32_t>& position);

// Every unplaced candidate follows an unplaced one, so following those from one of them revisits
// a candidate: that one is on a cycle, not merely downstream of it, and a refusal over the cycle names its unit type.
std::uint32_t cycleMember(const StepLists<std::uint32_t>& before, const Vector<std::uint32_t>& position, std::uint32_t start);

// Per candidate 1 where it lies on a cycle of the unplaced candidates `before` relates (a strongly connected set of more
// than one, or one following itself), 0 elsewhere: an unplaced candidate merely behind a cycle is on none.
Vector<std::uint8_t> candidatesOnCycles(const StepLists<std::uint32_t>& before, const Vector<std::uint32_t>& position);

// Places `placing`'s candidates, from a placing that left the cycle through `blocked`, a Prepare chunk declaring
// reads on each cycle met split in turn: placed following its unit's Prepare chunks alone. Whether every candidate
// is placed: false where a cycle holds no Prepare chunk left to split, which no split breaks; `before` then follows
// every Prepare chunk declaring reads split, so its cycles are the ones no split opens, and `position` keeps the last
// placing's, whose unplaced candidates hold every one of them.
bool placeAroundPrepares(SplitPlacement* placing, std::uint32_t blocked);

// Splices `placing`'s split Prepare chunks into its order where `splicesOf` finds them, each dispatch again a
// candidate of its own behind the others, and lists what every candidate follows (`linkedOf`).
void spliceDispatches(SplitPlacement* placing);

}  // namespace impl

}  // namespace rl5
