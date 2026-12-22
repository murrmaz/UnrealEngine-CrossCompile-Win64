// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "riglogic5/riglogic/CandidatePlacement.h"

#include "riglogic5/TypeDefs.h"
#include "riglogic5/riglogic/LinkedChunks.h"
#include "riglogic5/riglogic/Plan.h"
#include "riglogic5/riglogic/Slots.h"
#include "riglogic5/riglogic/StepLists.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace rl5 {

namespace impl {

// Whether `candidate` is a Prepare chunk declaring reads.
bool readingPrepare(const SplitPlacement& placing, std::uint32_t candidate) {
    const Candidate& named = (*placing.candidates)[candidate];
    const ChunkPorts& declared = placing.units[named.unitIndex].ports->chunks[named.chunk];
    return (declared.type == ChunkType::Prepare) && (declared.readPorts != 0u);
}

// What a candidate follows as placed: all it follows as declared, a split Prepare chunk its unit's Prepare chunks
// alone, the order of a unit's chunks and never one of a read.
struct FollowedAsPlaced {
    const SplitPlacement& placing;

    bool operator()(std::size_t candidate, std::uint32_t earlier) const {
        const Candidate& named = (*placing.candidates)[earlier];
        return (placing.split[candidate] == 0u) ||
               ((named.unitIndex == (*placing.candidates)[candidate].unitIndex) &&
                (placing.units[named.unitIndex].ports->chunks[named.chunk].type == ChunkType::Prepare));
    }
};

// A chunk following a split Prepare chunk, and that Prepare chunk.
struct Followed {
    std::uint32_t follower;
    std::uint32_t prepare;
};

// A dispatch of a split Prepare chunk spliced into the order ahead of the candidate at `place`.
struct Splice {
    std::uint32_t place;
    std::uint32_t prepare;
};

constexpr std::uint32_t kNoDispatch = UINT32_MAX;

// What a walk of a spliced order holds: per split Prepare chunk its latest dispatch and the place of it, kNoDispatch
// where none is yet, per candidate the split Prepare chunks that follow it as declared, and the lists of what each
// candidate follows it fills.
struct DispatchWalk {
    Vector<std::uint32_t> latest;
    Vector<std::uint32_t> latestPlace;
    StepLists<std::uint32_t> splitFollowers;
    StepLists<std::uint32_t> linked;
};

static Vector<std::uint32_t> splicedOrder(SplitPlacement* placing, const Vector<Splice>& splices);
static DispatchWalk linkedOf(const SplitPlacement& placing, const Vector<Splice>& splices);
static void linkDispatch(const SplitPlacement& placing, Splice dispatched, DispatchWalk* walk);
static void linkToDispatches(std::uint32_t step, DispatchWalk* walk);

void placeCandidates(const StepLists<std::uint32_t>& before, Vector<std::uint32_t>* order, Vector<std::uint32_t>* position) {
    MemoryResource* memRes = before.values.get_allocator().getMemoryResource();
    const auto numCandidates = static_cast<std::uint32_t>(position->size());
    StepLists<std::uint32_t> consumers{0u, memRes};
    consumers.invert(numCandidates, StepLists<std::uint32_t>::Entries{before});
    Vector<std::uint32_t> remaining{numCandidates, 0u, memRes};
    for (std::uint32_t i = 0u; i < numCandidates; ++i) {
        remaining[i] = static_cast<std::uint32_t>(before.of(i).size());
    }
    position->assign(numCandidates, numCandidates);
    order->clear();
    order->reserve(numCandidates);
    // The candidates nothing unplaced is ahead of, the lowest at the front: the next placed.
    Vector<std::uint32_t> ready{memRes};
    ready.reserve(numCandidates);
    const auto higher = [](std::uint32_t a, std::uint32_t b) { return a > b; };
    for (std::uint32_t i = 0u; i < numCandidates; ++i) {
        if (remaining[i] == 0u) {
            ready.push_back(i);
        }
    }
    std::make_heap(ready.begin(), ready.end(), higher);
    while (!ready.empty()) {
        std::pop_heap(ready.begin(), ready.end(), higher);
        const std::uint32_t next = ready.back();
        ready.pop_back();
        (*position)[next] = static_cast<std::uint32_t>(order->size());
        order->push_back(next);
        for (const std::uint32_t consumer : consumers.of(next)) {
            if (--remaining[consumer] == 0u) {
                ready.push_back(consumer);
                std::push_heap(ready.begin(), ready.end(), higher);
            }
        }
    }
}

std::uint32_t lowestUnplaced(const Vector<std::uint32_t>& position) {
    std::uint32_t lowest = 0u;
    while (position[lowest] != position.size()) {
        ++lowest;
    }
    return lowest;
}

// The first unplaced candidate `candidate` follows, itself where it follows none.
static std::uint32_t unplacedAhead(const StepLists<std::uint32_t>& before,
                                   const Vector<std::uint32_t>& position,
                                   std::uint32_t candidate) {
    for (const std::uint32_t earlier : before.of(candidate)) {
        if (position[earlier] == position.size()) {
            return earlier;
        }
    }
    return candidate;
}

std::uint32_t cycleMember(const StepLists<std::uint32_t>& before, const Vector<std::uint32_t>& position, std::uint32_t start) {
    const std::uint32_t numCandidates = static_cast<std::uint32_t>(position.size());
    Vector<std::uint8_t> visited{numCandidates, std::uint8_t{0u}, before.values.get_allocator().getMemoryResource()};
    std::uint32_t current = start;
    while (visited[current] == 0u) {
        visited[current] = 1u;
        current = unplacedAhead(before, position, current);
    }
    return current;
}

namespace {

constexpr std::uint32_t kUnentered = ~std::uint32_t{0u};

// A candidate the walk entered and the place in its list of the next candidate it follows.
struct WalkFrame {
    std::uint32_t candidate;
    std::uint32_t next;
};

// Tarjan's walk without recursion over the unplaced candidates, a frame per candidate entered.
struct CycleWalk {
    const StepLists<std::uint32_t>& before;
    const Vector<std::uint32_t>& position;
    std::uint32_t numCandidates;
    std::uint32_t numEntered;
    Vector<std::uint8_t> members;
    Vector<std::uint32_t> entered;
    Vector<std::uint32_t> lowest;
    Vector<std::uint8_t> stacked;
    Vector<std::uint32_t> stack;
    Vector<WalkFrame> frames;

    CycleWalk(const StepLists<std::uint32_t>& before_, const Vector<std::uint32_t>& position_, MemoryResource* memRes) :
        before(before_),
        position(position_),
        numCandidates{static_cast<std::uint32_t>(position_.size())},
        numEntered{},
        members{numCandidates, std::uint8_t{0u}, memRes},
        entered{numCandidates, kUnentered, memRes},
        lowest{numCandidates, 0u, memRes},
        stacked{numCandidates, std::uint8_t{0u}, memRes},
        stack{memRes},
        frames{memRes} {
    }

    void enter(std::uint32_t candidate) {
        entered[candidate] = numEntered;
        lowest[candidate] = numEntered;
        ++numEntered;
        stack.push_back(candidate);
        stacked[candidate] = 1u;
        frames.push_back(WalkFrame{candidate, 0u});
    }

    // Follows the top frame's next unplaced candidate, entering it where it is new.
    void follow(std::uint32_t current, std::uint32_t next) {
        if (position[next] != numCandidates) {
            return;
        }
        if (entered[next] == kUnentered) {
            enter(next);
        } else if (stacked[next] != 0u) {
            lowest[current] = std::min(lowest[current], entered[next]);
        }
    }

    // Leaves `current`, whose list is walked; where it heads a strongly connected set, marks the set's members on a cycle.
    void leave(std::uint32_t current, ConstArrayView<std::uint32_t> followed) {
        frames.pop_back();
        if (!frames.empty()) {
            const std::uint32_t caller = frames.back().candidate;
            lowest[caller] = std::min(lowest[caller], lowest[current]);
        }
        if (lowest[current] != entered[current]) {
            return;
        }
        std::size_t top = stack.size() - 1ul;
        while (stack[top] != current) {
            --top;
        }
        const bool cyclic =
            (stack.size() - top > 1ul) || (std::find(followed.begin(), followed.end(), current) != followed.end());
        for (std::size_t s = top; s < stack.size(); ++s) {
            stacked[stack[s]] = 0u;
            members[stack[s]] = cyclic ? std::uint8_t{1u} : std::uint8_t{0u};
        }
        stack.resize(top);
    }

    void walkFrom(std::uint32_t root) {
        enter(root);
        while (!frames.empty()) {
            const std::uint32_t current = frames.back().candidate;
            const ConstArrayView<std::uint32_t> followed = before.of(current);
            if (frames.back().next < followed.size()) {
                follow(current, followed[frames.back().next++]);
            } else {
                leave(current, followed);
            }
        }
    }
};

}  // namespace

Vector<std::uint8_t> candidatesOnCycles(const StepLists<std::uint32_t>& before, const Vector<std::uint32_t>& position) {
    CycleWalk walk{before, position, before.values.get_allocator().getMemoryResource()};
    for (std::uint32_t root = 0u; root < walk.numCandidates; ++root) {
        if ((position[root] == walk.numCandidates) && (walk.entered[root] == kUnentered)) {
            walk.walkFrom(root);
        }
    }
    return std::move(walk.members);
}

// A Prepare chunk declaring reads and not yet split on the cycle through `member`, which `cycleMember` found:
// the walk it took, from `member` on, closes there. The number of candidates where the cycle holds none.
static std::uint32_t prepareOnCycle(const SplitPlacement& placing, std::uint32_t member) {
    std::uint32_t current = member;
    do {
        if ((placing.split[current] == 0u) && readingPrepare(placing, current)) {
            return current;
        }
        current = unplacedAhead(*placing.before, *placing.position, current);
    } while (current != member);
    return static_cast<std::uint32_t>(placing.split.size());
}

// Splits every Prepare chunk declaring reads in `placing`'s `before`: the cycles it then holds are those no split opens,
// whichever cycle the placing met first.
static void splitEveryPrepare(SplitPlacement* placing) {
    for (std::uint32_t candidate = 0u; candidate < placing->split.size(); ++candidate) {
        if (readingPrepare(*placing, candidate)) {
            placing->split[candidate] = 1u;
        }
    }
    placing->before->retain(FollowedAsPlaced{*placing});
}

bool placeAroundPrepares(SplitPlacement* placing, std::uint32_t blocked) {
    const StepLists<std::uint32_t>& before = *placing->before;
    placing->declared.values.assign(before.values.begin(), before.values.end());
    placing->declared.first.assign(before.first.begin(), before.first.end());
    placing->split.assign(placing->position->size(), std::uint8_t{0u});
    std::uint32_t member = blocked;
    while (true) {
        const std::uint32_t prepare = prepareOnCycle(*placing, member);
        if (prepare == placing->split.size()) {
            splitEveryPrepare(placing);
            return false;
        }
        placing->split[prepare] = 1u;
        placing->before->retain(FollowedAsPlaced{*placing});
        placeCandidates(*placing->before, placing->order, placing->position);
        if (placing->order->size() == placing->position->size()) {
            return true;
        }
        member = cycleMember(*placing->before, *placing->position, lowestUnplaced(*placing->position));
    }
}

// Per candidate of `placing` the nearest Prepare chunk declared ahead of it in its unit, the number of candidates
// where none is.
static Vector<std::uint32_t> preparesOf(const SplitPlacement& placing) {
    const Vector<Candidate>& candidates = *placing.candidates;
    const auto numCandidates = static_cast<std::uint32_t>(candidates.size());
    Vector<std::uint32_t> prepares{numCandidates, numCandidates, placing.split.get_allocator().getMemoryResource()};
    for (std::uint32_t i = 1u; i < numCandidates; ++i) {
        if (candidates[i - 1u].unitIndex != candidates[i].unitIndex) {
            continue;
        }
        const ChunkType ahead = placing.units[candidates[i - 1u].unitIndex].ports->chunks[candidates[i - 1u].chunk].type;
        prepares[i] = (ahead == ChunkType::Prepare) ? (i - 1u) : prepares[i - 1u];
    }
    return prepares;
}

// Whether `writer` writes a slot both `followed.follower` and `followed.prepare` read.
static bool writesWhatBothRead(const SplitPlacement& placing, std::uint32_t writer, Followed followed) {
    const Vector<Candidate>& candidates = *placing.candidates;
    const UnitPorts& ports = *placing.units[candidates[followed.follower].unitIndex].ports;
    for (std::size_t s = 0ul; s < kNumAddressSpaces; ++s) {
        const SlotList written = placing.linkedChunks.writesOf(candidates[writer], s);
        const SlotList listed = ports.reads(candidates[followed.prepare].chunk, s);
        for (const Slot read : ports.reads(candidates[followed.follower].chunk, s)) {
            if (std::binary_search(written.begin(), written.end(), read) &&
                (std::find(listed.begin(), listed.end(), read) != listed.end())) {
                return true;
            }
        }
    }
    return false;
}

// The place, in `placing`'s order, a dispatch of the split Prepare chunk `followed.prepare` has to stand at for
// `followed.follower` to read what it listed: one behind the latest writer placed from `firstBehind` on of a slot
// both read, zero where none is.
static std::uint32_t relistingPlace(const SplitPlacement& placing, Followed followed, std::uint32_t firstBehind) {
    std::uint32_t place = 0u;
    for (const std::uint32_t writer : placing.before->of(followed.follower)) {
        const std::uint32_t written = (*placing.position)[writer];
        if ((written >= firstBehind) && (written >= place) && (writer != followed.prepare) &&
            writesWhatBothRead(placing, writer, followed)) {
            place = written + 1u;
        }
    }
    return place;
}

// Where `placing`'s split Prepare chunks are dispatched again, by place ascending: ahead of a follower that
// reads a slot it read with a writer placed behind its latest dispatch, ahead of the stretch of its unit's
// consecutive chunks the follower stands in where every such writer stands ahead of it.
static Vector<Splice> splicesOf(const SplitPlacement& placing) {
    const Vector<std::uint32_t>& order = *placing.order;
    const Vector<Candidate>& candidates = *placing.candidates;
    const auto numCandidates = static_cast<std::uint32_t>(candidates.size());
    MemoryResource* memRes = placing.split.get_allocator().getMemoryResource();
    const Vector<std::uint32_t> prepares = preparesOf(placing);
    // Per split Prepare chunk the first place behind its latest dispatch.
    Vector<std::uint32_t> firstBehind{numCandidates, 0u, memRes};
    Vector<Splice> splices{memRes};
    std::uint32_t stretchFirst = 0u;
    for (std::uint32_t place = 0u; place < numCandidates; ++place) {
        const Candidate& candidate = candidates[order[place]];
        const bool continues = (place != 0u) && (candidates[order[place - 1u]].unitIndex == candidate.unitIndex) &&
                               (candidates[order[place - 1u]].chunk + 1u == candidate.chunk);
        stretchFirst = continues ? stretchFirst : place;
        const std::uint32_t prepare = prepares[order[place]];
        if (placing.split[order[place]] != 0u) {
            firstBehind[order[place]] = place + 1u;
        }
        if ((prepare == numCandidates) || (placing.split[prepare] == 0u)) {
            continue;
        }
        const std::uint32_t relisted = relistingPlace(placing, Followed{order[place], prepare}, firstBehind[prepare]);
        if (relisted != 0u) {
            firstBehind[prepare] = std::max(relisted, stretchFirst);
            splices.push_back(Splice{firstBehind[prepare], prepare});
        }
    }
    // A unit's chunks are consecutive candidates, ascending: two Prepare chunks spliced at one place stand in chunk
    // order.
    std::sort(splices.begin(), splices.end(), [](const Splice& a, const Splice& b) {
        return (a.place != b.place) ? (a.place < b.place) : (a.prepare < b.prepare);
    });
    return splices;
}

void spliceDispatches(SplitPlacement* placing) {
    const Vector<Splice> splices = splicesOf(*placing);
    Vector<std::uint32_t> spliced = splicedOrder(placing, splices);
    placing->order->swap(spliced);
    const auto numPlaces = static_cast<std::uint32_t>(placing->order->size());
    placing->position->assign(numPlaces, numPlaces);
    for (std::uint32_t place = 0u; place < numPlaces; ++place) {
        (*placing->position)[(*placing->order)[place]] = place;
    }
    DispatchWalk walk = linkedOf(*placing, splices);
    std::swap(*placing->before, walk.linked);
}

// `placing`'s order with `splices` spliced in, each a candidate appended to `placing`'s, numbered in splice order.
static Vector<std::uint32_t> splicedOrder(SplitPlacement* placing, const Vector<Splice>& splices) {
    Vector<Candidate>& candidates = *placing->candidates;
    const auto numCandidates = static_cast<std::uint32_t>(candidates.size());
    Vector<std::uint32_t> spliced{placing->split.get_allocator().getMemoryResource()};
    spliced.reserve(numCandidates + splices.size());
    for (std::uint32_t place = 0u, next = 0u; place < numCandidates; ++place) {
        for (; (next < splices.size()) && (splices[next].place == place); ++next) {
            const Candidate again = candidates[splices[next].prepare];
            spliced.push_back(numCandidates + next);
            candidates.push_back(again);
        }
        spliced.push_back((*placing->order)[place]);
    }
    return spliced;
}

// What each candidate of `placing`, its order spliced with `splices`, follows: a dispatch of a split Prepare chunk
// its unit's Prepare chunks, the dispatch of it ahead and what was placed since, of its followers and of the writers
// of its reads; any other candidate what it follows as placed, its latest dispatch ahead in place of a split Prepare
// chunk, and the latest dispatch ahead of each split Prepare chunk a read of which it writes. So two steps reading and
// writing one slot stay ordered, and a dispatch rewriting the state its followers read follows every one that read it.
static DispatchWalk linkedOf(const SplitPlacement& placing, const Vector<Splice>& splices) {
    const Vector<std::uint32_t>& order = *placing.order;
    const auto numPlaces = static_cast<std::uint32_t>(order.size());
    const auto numCandidates = static_cast<std::uint32_t>(numPlaces - splices.size());
    MemoryResource* memRes = placing.split.get_allocator().getMemoryResource();
    DispatchWalk walk{Vector<std::uint32_t>{numCandidates, kNoDispatch, memRes},
                      Vector<std::uint32_t>{numCandidates, kNoDispatch, memRes},
                      StepLists<std::uint32_t>{0u, memRes},
                      StepLists<std::uint32_t>{numPlaces, memRes}};
    StepLists<std::uint32_t> splitDeclared{0u, memRes};
    splitDeclared.values.assign(placing.declared.values.begin(), placing.declared.values.end());
    splitDeclared.first.assign(placing.declared.first.begin(), placing.declared.first.end());
    splitDeclared.retain([&placing](std::size_t prepare, std::uint32_t) { return placing.split[prepare] != 0u; });
    walk.splitFollowers.invert(numCandidates, StepLists<std::uint32_t>::Entries{splitDeclared});
    for (std::uint32_t place = 0u; place < numPlaces; ++place) {
        const std::uint32_t step = order[place];
        const std::uint32_t source = (step < numCandidates) ? step : splices[step - numCandidates].prepare;
        for (const std::uint32_t earlier : placing.before->of(source)) {
            walk.linked.push(step, (placing.split[earlier] != 0u) ? walk.latest[earlier] : earlier);
        }
        if (placing.split[source] == 0u) {
            linkToDispatches(step, &walk);
        } else {
            linkDispatch(placing, Splice{place, source}, &walk);
        }
    }
    walk.linked.compact();
    walk.linked.distinct();
    return walk;
}

// Lists for `dispatched`, a dispatch of a split Prepare chunk at its place in `placing`'s spliced order, the dispatch
// of it ahead and what was placed since, of its followers and of the writers of its reads, and makes it the latest.
static void linkDispatch(const SplitPlacement& placing, Splice dispatched, DispatchWalk* walk) {
    const Vector<std::uint32_t>& order = *placing.order;
    const std::uint32_t prepare = dispatched.prepare;
    const std::uint32_t step = order[dispatched.place];
    const ConstArrayView<std::uint32_t> written = placing.declared.of(prepare);
    const std::uint32_t from = (walk->latestPlace[prepare] == kNoDispatch) ? 0u : walk->latestPlace[prepare];
    for (std::uint32_t since = from; since < dispatched.place; ++since) {
        const std::uint32_t placed = order[since];
        if (placed >= placing.split.size()) {
            continue;
        }
        const ConstArrayView<std::uint32_t> followed = placing.before->of(placed);
        if (std::binary_search(written.begin(), written.end(), placed) ||
            std::binary_search(followed.begin(), followed.end(), prepare)) {
            walk->linked.push(step, placed);
        }
    }
    if (walk->latest[prepare] != kNoDispatch) {
        walk->linked.push(step, walk->latest[prepare]);
    }
    walk->latest[prepare] = step;
    walk->latestPlace[prepare] = dispatched.place;
}

// Lists for `step`, a candidate no split Prepare chunk is, the latest dispatch ahead of it of each split one a read
// of which it writes.
static void linkToDispatches(std::uint32_t step, DispatchWalk* walk) {
    for (const std::uint32_t prepare : walk->splitFollowers.of(step)) {
        if (walk->latest[prepare] != kNoDispatch) {
            walk->linked.push(step, walk->latest[prepare]);
        }
    }
}

}  // namespace impl

}  // namespace rl5
