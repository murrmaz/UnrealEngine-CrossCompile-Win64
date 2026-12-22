// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "dna3algo/ValidationContext.h"

#include "dna3algo/Common.h"

#include <dna3/LODSets.h>
#include <dna3/Types.h>
#include <dna3/views/Descriptor.h>

#include <n2io/Buffer.h>
#include <n2io/TypeDefs.h>

#include <pma/TypeDefs.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace dna3algo {

namespace validation {

namespace {

Issue lodSetIssue(IssueCode code, n2io::LengthType chunk, const char* field) {
    Issue issue = makeIssue(code, static_cast<n2io::UnitId>(chunk), field);
    issue.unit = "descriptor";
    return issue;
}

// A frame's LOD sets as stored, taken once a frame: validate checks them in
// reads of its own, parallel to dna3::LODSets'.
struct StoredSets {
    n2io::Buffer<const dna3::LODRange> lodSpans;
    n2io::Buffer<const std::uint32_t> lodGapOffsets;
    n2io::Buffer<const std::uint32_t> lodGapLengths;
    n2io::Buffer<const dna3::LODRange> lodGaps;
};

// Whether the gap pool is packed: the two columns as long as `lodSpans`, or
// both empty exactly when the pool is; each offset the sum of the lengths
// before it, and the pool their whole sum; the first violation reported.
bool checkPacking(Reporter& reporter, const StoredSets& lods) {
    const n2io::LengthType chunks = lods.lodSpans.length();
    const n2io::LengthType offsets = lods.lodGapOffsets.length();
    const n2io::LengthType lengths = lods.lodGapLengths.length();
    if (offsets == 0u && lengths == 0u && lods.lodGaps.length() == 0u) {
        return true;
    }
    if (offsets != chunks || lengths != chunks) {
        Issue issue = lodSetIssue(IssueCode::LODSetPoolUnpacked, 0u, offsets != chunks ? "lodGapOffsets" : "lodGapLengths");
        issue.index = offsets != chunks ? offsets : lengths;
        reporter.report(issue);
        return false;
    }
    std::uint64_t sum = 0u;
    for (n2io::LengthType c = 0u; c < chunks; ++c) {
        if (lods.lodGapOffsets[c] != sum) {
            Issue issue = lodSetIssue(IssueCode::LODSetPoolUnpacked, c, "lodGapOffsets");
            issue.index = lods.lodGapOffsets[c];
            reporter.report(issue);
            return false;
        }
        sum += lods.lodGapLengths[c];
    }
    if (lods.lodGaps.length() != sum || sum == 0u) {
        Issue issue = lodSetIssue(IssueCode::LODSetPoolUnpacked, chunks, "lodGaps");
        issue.index = lods.lodGaps.length();
        reporter.report(issue);
        return false;
    }
    return true;
}

// The gaps of chunk `c` of a packed pool as stored, canonical or not.
av::ConstArrayView<dna3::LODRange> chunkGaps(const StoredSets& lods, n2io::LengthType c) {
    if (lods.lodGapLengths.length() == 0u) {
        return av::ConstArrayView<dna3::LODRange>{};
    }
    return av::ConstArrayView<dna3::LODRange>{lods.lodGaps.data() + lods.lodGapOffsets[c], lods.lodGapLengths[c]};
}

// Each chunk's span against the declared numLODs (every span stating a LOD when
// it declares none) and each span and gap against the canonical form.
void checkSets(Context& ctx, Reporter& reporter, const StoredSets& lods, std::uint32_t numLODs) {
    const n2io::LengthType chunks = lods.lodSpans.length();
    for (n2io::LengthType c = 0u; c < chunks && reporter.keepWalking(); ++c) {
        const dna3::LODRange span = lods.lodSpans[c];
        const auto gaps = chunkGaps(lods, c);
        if (noLOD(span) && gaps.size() == 0u) {
            continue;
        }
        if (span.first > span.last) {
            ctx.setsChecked = false;
            reporter.report(lodSetIssue(IssueCode::LODSetInvalid, c, "lodSpans"));
            continue;
        }
        if (numLODs == 0u || span.last >= numLODs) {
            Issue issue = lodSetIssue(IssueCode::LODSetBeyondDeclared, c, "lodSpans");
            issue.lod = std::max(span.first, numLODs);
            reporter.report(issue);
        }
        const n2io::LengthType begin = lods.lodGapLengths.length() != 0u ? lods.lodGapOffsets[c] : 0u;
        for (std::size_t g = 0u; g < gaps.size() && reporter.keepWalking(); ++g) {
            const dna3::LODRange gap = gaps[g];
            const std::uint64_t floor = g == 0u ? std::uint64_t{span.first} : std::uint64_t{gaps[g - 1u].last} + 1u;
            if (gap.first > gap.last || gap.first <= floor || gap.last >= span.last) {
                ctx.setsChecked = false;
                Issue issue = lodSetIssue(IssueCode::LODSetInvalid, c, "lodGaps");
                issue.index = begin + g;
                reporter.report(issue);
            }
        }
    }
}

// Whether chunk `a`'s set orders before chunk `b`'s: by span, then gap by
// gap.
bool setBefore(const StoredSets& lods, std::uint32_t a, std::uint32_t b) {
    const dna3::LODRange x = lods.lodSpans[a];
    const dna3::LODRange y = lods.lodSpans[b];
    if (x.first != y.first || x.last != y.last) {
        return x.first != y.first ? x.first < y.first : x.last < y.last;
    }
    const auto gx = chunkGaps(lods, a);
    const auto gy = chunkGaps(lods, b);
    std::size_t i = 0u;
    for (; i < gx.size() && i < gy.size(); ++i) {
        if (gx[i].first != gy[i].first || gx[i].last != gy[i].last) {
            return gx[i].first != gy[i].first ? gx[i].first < gy[i].first : gx[i].last < gy[i].last;
        }
    }
    return i == gx.size() && i != gy.size();
}

// Two chunks stating one set, the empty one aside: the chunks ordered by
// set, then by id, so each span of one set is adjacent and its first chunk
// the one the others repeat.
void checkDuplicates(const Context& ctx, Reporter& reporter, const StoredSets& lods) {
    const n2io::LengthType numChunks = lods.lodSpans.length();
    auto chunks = impl::makeVec<std::uint32_t>(ctx.alloc);
    chunks.reserve(static_cast<std::size_t>(numChunks));
    for (n2io::LengthType c = 0u; c < numChunks; ++c) {
        if (!noLOD(lods.lodSpans[c])) {
            chunks.push_back(static_cast<std::uint32_t>(c));
        }
    }
    std::sort(chunks.begin(), chunks.end(), [&lods](std::uint32_t a, std::uint32_t b) {
        return setBefore(lods, a, b) || (!setBefore(lods, b, a) && a < b);
    });
    std::size_t first = 0u;
    for (std::size_t k = 1u; k < chunks.size() && reporter.keepWalking(); ++k) {
        if (setBefore(lods, chunks[first], chunks[k])) {
            first = k;
            continue;
        }
        Issue issue = lodSetIssue(IssueCode::LODSetDuplicate, chunks[k], "lodSpans");
        issue.subIndex = chunks[first];
        reporter.report(issue);
    }
}

}  // namespace

void checkLODSets(Context& ctx, Reporter& reporter) {
    for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
        const Frame& frame = ctx.frames[fx];
        const auto descriptor = frame.fragment->descriptor();
        const StoredSets lods{descriptor.lodSpans(),
                              descriptor.lodGapOffsets(),
                              descriptor.lodGapLengths(),
                              descriptor.lodGaps()};
        if (lods.lodSpans.length() == 0u) {
            const n2io::LengthType pool = lods.lodGaps.length();
            if (pool != 0u) {
                reporter.setFrame(*frame.fragment);
                Issue issue = lodSetIssue(IssueCode::LODSetPoolUnpacked, 0u, "lodGaps");
                issue.index = pool;
                reporter.report(issue);
            }
            continue;
        }
        reporter.setFrame(*frame.fragment);
        if (!checkPacking(reporter, lods)) {
            ctx.setsChecked = false;
            continue;
        }
        checkSets(ctx, reporter, lods, frame.numLODs);
        checkDuplicates(ctx, reporter, lods);
    }
}

}  // namespace validation

}  // namespace dna3algo
