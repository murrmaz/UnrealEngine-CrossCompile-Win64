// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include <dna3tools/Convert.h>
#include <dna3tools/Report.h>

#include "dna3tools/Containers.h"
#include "dna3tools/DNAConversion.h"
#include "dna3tools/DriverActivity.h"
#include "dna3tools/FormatOrder.h"
#include "dna3tools/FormatSchema.h"
#include "dna3tools/ImportPasses.h"
#include "dna3tools/MergeGuard.h"
#include "dna3tools/Objects.h"
#include "dna3tools/OutputStream.h"
#include "dna3tools/ReportAccess.h"

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Views.h>
#include <dna3/types/Aliases.h>
#include <dna3algo/LODs.h>

#include <arrayview/ArrayView.h>

#include <n2io/Macros.h>
#include <n2io/PersistentId.h>

#include <pma/MemoryResource.h>
#include <pma/ScopedPtr.h>

#include <raf/RegionAffiliationBinaryStreamReader.h>
#include <raf/RegionAffiliationBinaryStreamWriter.h>
#include <raf/RegionAffiliationReader.h>
#include <raf/RegionAffiliationWriter.h>

#include <status/Status.h>

#include <utility>

#include <trio/streams/MemoryStream.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3tools {

namespace {

// Flat `pidByGlobal[g]`: an object's global index (as the legacy formats number
// it) -> its DNA3 PID. Walks the slot map of every chunk below `chunkSpan` and
// sorts by ordinal; ids are assigned in the order of the global index, so the
// sorted position is the global index.
template<class ViewFn>
PidVec gatherPidsByGlobal(ViewFn&& viewFn, n2io::UnitId chunkSpan, const pma::PolyAllocator<char>& alloc) {
    auto pids = impl::makeVec<n2io::PersistentId>(alloc);
    for (std::uint32_t L = 0; L < chunkSpan; ++L) {
        const auto ids = viewFn(L).ids();
        for (std::uint32_t i = 0; i < ids.length(); ++i)
            pids.push_back(ids[i]);
    }
    std::sort(pids.begin(), pids.end(), [](n2io::PersistentId a, n2io::PersistentId b) { return a.ordinal() < b.ordinal(); });
    return pids;
}

// Whether `mesh`'s vertex count `declared` is that of the positions the
// image holds for it, or of its skin where it holds none.
bool numVerticesBacked(const dna3::Fragment& fragment, n2io::PersistentId mesh, std::uint32_t declared) {
    const MeshNumVertices held = numVerticesOf(fragment, mesh);
    return held.numVertices == declared &&
           (held.source == NumVerticesSource::Positions || held.source == NumVerticesSource::SkinWeights);
}

// Whether a region of set `set` among unit 0's lists split map `splitMap`.
bool setListsSplitMap(const dna3::Fragment& fragment, n2io::PersistentId set, n2io::PersistentId splitMap) {
    const auto mr = fragment.mixRegions(0);
    const auto setIds = mr.mixRegionSetIds();
    const auto splitMapIds = mr.splitMapIds();
    const n2io::LengthType numRows = std::min(mr.ids().length(), setIds.length());
    for (n2io::LengthType g = 0u; g < numRows; ++g) {
        if (setIds[g] != set) {
            continue;
        }
        const auto sids = entryAt(splitMapIds, g, n2io::Buffer<const n2io::PersistentId>{});
        for (n2io::LengthType s = 0u; s < sids.length(); ++s) {
            if (sids[s] == splitMap) {
                return true;
            }
        }
    }
    return false;
}

// The length of the vertex table the RAF export writes of `mesh` for set
// `set`, the mesh's entry declaring `declared` vertices.
std::uint32_t rafVertexTableLength(const dna3::Fragment& fragment,
                                   n2io::PersistentId set,
                                   n2io::PersistentId mesh,
                                   std::uint32_t declared) {
    std::uint32_t longestMask = 0u;
    for (std::uint32_t chunk = 0u; chunk < fragment.unitIdSpan(); ++chunk) {
        const auto masks = fragment.splitMapMasks(chunk).masks();
        for (n2io::LengthType i = 0u; i < masks.length(); ++i) {
            const auto mask = masks[i];
            const auto length = static_cast<std::uint32_t>(mask.weights().length());
            if (mask.meshId() == mesh && length > longestMask && setListsSplitMap(fragment, set, mask.splitMapId())) {
                longestMask = length;
            }
        }
    }
    return numVerticesBacked(fragment, mesh, declared) ? std::max(declared, longestMask) : longestMask;
}

// A (region, mesh) pair a vertex affiliation names: one split map and its
// one mask of `numVertices` weights, its mesh's count, stored in its mesh's
// `chunk` at `entry` among that chunk's.
struct RegionMeshMask {
    std::uint16_t region;
    std::uint16_t mesh;
    n2io::UnitId chunk;
    n2io::LengthType entry;
    std::uint32_t numVertices;
};

bool regionMajor(const RegionMeshMask& lhs, const RegionMeshMask& rhs) {
    return lhs.region != rhs.region ? lhs.region < rhs.region : lhs.mesh < rhs.mesh;
}

bool meshMajor(const RegionMeshMask& lhs, const RegionMeshMask& rhs) {
    return lhs.mesh != rhs.mesh ? lhs.mesh < rhs.mesh : lhs.region < rhs.region;
}

// RAF's readers count a table in 16 bits.
bool numObjectsGate(const char* caller, const char* verb, const char* holder, const char* objects, std::size_t numObjects) {
    if (numObjects <= 0xFFFFu)
        return true;
    std::fprintf(stderr,
                 "%s: the %s holds %zu %s, more than RAF's count names; the %s refuses\n",
                 caller,
                 holder,
                 numObjects,
                 objects,
                 verb);
    return false;
}

// The lengths a RAF's bytes state for its three tables, walked ahead of the
// reader: it allocates what they state and no accessor of it states them.
// `ended` where the bytes stop short of the region count, `unclosed` where
// the three bytes the reader loads behind the tables are not RAF's end
// signature. Bytes short of the header, or of another signature or version,
// state none: the reader refuses those unread.
struct RAFTableLengths {
    std::size_t meshes;
    std::size_t joints;
    std::size_t regions;
    bool ended;
    bool unclosed;
};

class RAFByteWalk {
public:
    explicit RAFByteWalk(av::ConstArrayView<char> bytes_) :
        bytes{bytes_},
        at{0u},
        ended{false} {
    }

    // A big-endian unsigned of `width` bytes; zero once the bytes ended.
    std::uint32_t take(std::size_t width) {
        if (ended || width > bytes.size() - at) {
            ended = true;
            return 0u;
        }
        std::uint32_t value = 0u;
        for (std::size_t i = 0; i < width; ++i)
            value = (value << 8u) | static_cast<std::uint8_t>(bytes[at + i]);
        at += width;
        return value;
    }

    // Passes over one list: its length, then that many elements of `width`.
    void skipList(std::size_t width) {
        const std::uint64_t size = std::uint64_t{take(4u)} * width;
        if (ended || size > bytes.size() - at) {
            ended = true;
            return;
        }
        at += static_cast<std::size_t>(size);
    }

    bool atEnd() const {
        return ended;
    }

private:
    av::ConstArrayView<char> bytes;
    std::size_t at;
    bool ended;
};

RAFTableLengths rafTableLengths(av::ConstArrayView<char> rafBytes) {
    RAFByteWalk walk{rafBytes};
    RAFTableLengths lengths{};
    // "RAF" and the generation, then the version: 1.0 or 1.1.
    const std::uint32_t signature = walk.take(3u);
    const std::uint32_t generation = walk.take(2u);
    const std::uint32_t version = walk.take(2u);
    if (walk.atEnd() || signature != 0x524146u || generation != 1u || version > 1u)
        return lengths;
    // An affiliation is a list of 16-bit region indices and a list of 32-bit
    // weights, in either order by version: both are passed over alike.
    const auto skipAffiliation = [&walk, version]() {
        walk.skipList(version == 0u ? 4u : 2u);
        walk.skipList(version == 0u ? 2u : 4u);
    };
    lengths.meshes = walk.take(4u);
    for (std::size_t m = 0; m < lengths.meshes && !walk.atEnd(); ++m) {
        const std::uint32_t vertices = walk.take(4u);
        for (std::uint32_t v = 0; v < vertices && !walk.atEnd(); ++v)
            skipAffiliation();
    }
    lengths.joints = walk.take(4u);
    for (std::size_t j = 0; j < lengths.joints && !walk.atEnd(); ++j)
        skipAffiliation();
    // Version 1.0 states its region count in 16 bits.
    lengths.regions = walk.take(version == 0u ? 2u : 4u);
    lengths.ended = walk.atEnd();
    // Version 1.1 names each region; "FAR" closes either.
    for (std::size_t r = 0; version == 1u && r < lengths.regions && !walk.atEnd(); ++r)
        walk.skipList(1u);
    const std::uint32_t endSignature = walk.take(3u);
    lengths.unclosed = !walk.atEnd() && endSignature != 0x464152u;
    return lengths;
}

// The RAF objects of one kind the rig does not carry whose affiliations
// name a region: no element can store them, so they leave the import as
// one Loss entry.
struct DroppedPastRig {
    std::uint16_t numObjects = 0;
    std::uint16_t first = 0;
    std::uint16_t last = 0;
    std::size_t affiliations = 0;

    void add(std::uint16_t index, std::size_t n) {
        if (numObjects == 0u)
            first = index;
        last = index;
        ++numObjects;
        affiliations += n;
    }
};

// The affiliations among the first `n` of `idx` that name a region, the ones
// the rig would have stored.
std::size_t namedAffiliations(av::ConstArrayView<std::uint16_t> idx, std::size_t n, std::uint16_t numRegions) {
    std::size_t named = 0;
    for (std::size_t k = 0; k < n; ++k) {
        if (idx[k] < numRegions)
            ++named;
    }
    return named;
}

void reportDroppedPastRig(Report& report,
                          const char* setName,
                          const char* objects,
                          const char* affiliations,
                          const DroppedPastRig& dropped) {
    if (dropped.numObjects == 0u)
        return;
    char note[320];
    std::snprintf(note,
                  sizeof(note),
                  "mixRegionSet \"%s\": the RAF affiliates %s %u..%u the rig does not carry (%u %s, %zu %s); dropped",
                  setName,
                  objects,
                  static_cast<unsigned>(dropped.first),
                  static_cast<unsigned>(dropped.last),
                  static_cast<unsigned>(dropped.numObjects),
                  objects,
                  dropped.affiliations,
                  affiliations);
    addNote(report, Report::Code::RAFAffiliationsPastRig, note);
}

bool mixRegionSetNamed(const dna3::Fragment& fragment, const char* name, std::size_t length) {
    const auto names = fragment.mixRegionSets().names();
    for (std::uint32_t i = 0; i < names.length(); ++i) {
        const auto held = names[i];
        if (held.length() == length && (length == 0u || std::memcmp(held.data(), name, length) == 0))
            return true;
    }
    return false;
}

struct RAFSetName {
    char text[16];
    std::size_t length;
};

RAFSetName authoredSetName(const dna3::Fragment& fragment) {
    RAFSetName name{};
    for (unsigned n = 0u;; ++n) {
        const int written = std::snprintf(name.text, sizeof(name.text), "raf%u", n);
        name.length = static_cast<std::size_t>(written);
        if (!mixRegionSetNamed(fragment, name.text, name.length))
            return name;
    }
}

// Author one RAF file as an additional MixRegionSet appended to the fragment.
// RAF is joint-major / vertex-major; DNA3 mix regions are region-major, so both
// affiliation tables are transposed: joint affiliations become each region's
// (jointIds, jointWeights), and each mesh's vertex affiliations become a
// SplitMap per (region, mesh), referenced by the region's splitMapIds.
// False, reported: ahead of the first write on a vertex table importRAFBytes
// refuses; with the set partly authored, for the caller to
// restore its capture, when a grow refuses (an exhausted ordinal counter, an
// engine refusal).
N2IO_IGNORE_USELESS_CAST_PUSH
bool authorRAFSet(const raf::RegionAffiliationReader& reader,
                  dna3::Fragment& fragment,
                  Report& report,
                  const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numRegions = reader.getRegionCount();
    if (numRegions == 0u)
        return true;
    const RAFSetName setName = authoredSetName(fragment);

    const n2io::UnitId chunks = chunkSpanOf(fragment);
    const auto jointPid = gatherPidsByGlobal([&](std::uint32_t L) { return asConst(fragment).joints(L); }, chunks, alloc);
    const auto meshPid = gatherPidsByGlobal([&](std::uint32_t L) { return asConst(fragment).meshes(L); }, chunks, alloc);
    const auto meshSlots = objectSlots(asConst(fragment), dna3::objects::Mesh, alloc);

    // Transpose joint-major affiliations to region-major joint PIDs + weights.
    auto regionJointIds = impl::makeVec<pma::Vector<n2io::PersistentId>>(alloc);
    regionJointIds.resize(numRegions);
    auto regionJointWeights = impl::makeVec<pma::Vector<float>>(alloc);
    regionJointWeights.resize(numRegions);
    DroppedPastRig droppedJoints;
    const std::uint16_t numJoints = reader.getJointCount();
    for (std::uint16_t j = 0; j < numJoints; ++j) {
        const auto idx = reader.getJointRegionIndices(j);
        const auto wts = reader.getJointRegionAffiliation(j);
        const std::size_t n = std::min(idx.size(), wts.size());
        const n2io::PersistentId joint = j < jointPid.size() ? jointPid[j] : n2io::PersistentId{};
        if (joint == n2io::PersistentId{}) {
            const std::size_t named = namedAffiliations(idx, n, numRegions);
            if (named != 0u)
                droppedJoints.add(j, named);
            continue;
        }
        for (std::size_t k = 0; k < n; ++k) {
            const std::uint16_t r = idx[k];
            if (r >= numRegions)
                continue;
            regionJointIds[r].push_back(joint);
            regionJointWeights[r].push_back(wts[k]);
        }
    }

    // The (region, mesh) pairs the vertex affiliations name, each once, in
    // region-major order - the order of the split maps and of their masks.
    auto masks = impl::makeVec<RegionMeshMask>(alloc);
    // The last mesh that named each region, as its index plus one.
    pma::Vector<std::uint32_t> namedBy(numRegions, 0u, alloc);
    DroppedPastRig droppedMeshes;
    auto shortTables = impl::makeString("", 0u, alloc);
    const std::uint16_t numMeshes = reader.getMeshCount();
    for (std::uint16_t m = 0; m < numMeshes; ++m) {
        const std::uint32_t numVtx = reader.getVertexCount(m);
        const auto namedOf = [&]() {
            std::size_t named = 0;
            for (std::uint32_t v = 0; v < numVtx; ++v) {
                const auto idx = reader.getVertexRegionIndices(m, v);
                const auto wts = reader.getVertexRegionAffiliation(m, v);
                named += namedAffiliations(idx, std::min(idx.size(), wts.size()), numRegions);
            }
            return named;
        };
        const auto stored = m < meshPid.size() ? meshSlots.find(meshPid[m]) : meshSlots.end();
        if (stored == meshSlots.end()) {
            const std::size_t named = namedOf();
            if (named != 0u)
                droppedMeshes.add(m, named);
            continue;
        }
        const dna3algo::ObjectSlot at = stored->second;
        const std::uint32_t declared = storedMeshTopology(asConst(fragment), at.unit, at.slot).numVertices;
        if (numVtx > declared ||
            (numVtx < declared && namedOf() != 0u && !numVerticesBacked(asConst(fragment), meshPid[m], declared))) {
            std::fprintf(stderr,
                         "authorRAFSet: the RAF states %u vertices for mesh %u, which declares %u; the import refuses\n",
                         static_cast<unsigned>(numVtx),
                         static_cast<unsigned>(m),
                         static_cast<unsigned>(declared));
            return false;
        }
        if (numVtx < declared && namedOf() != 0u) {
            char table[64];
            std::snprintf(table,
                          sizeof(table),
                          "%smesh %u %u of %u",
                          shortTables.empty() ? "" : ", ",
                          static_cast<unsigned>(m),
                          static_cast<unsigned>(numVtx),
                          static_cast<unsigned>(declared));
            shortTables.append(table);
        }
        for (std::uint32_t v = 0; v < numVtx; ++v) {
            const auto idx = reader.getVertexRegionIndices(m, v);
            const auto wts = reader.getVertexRegionAffiliation(m, v);
            const std::size_t n = std::min(idx.size(), wts.size());
            for (std::size_t k = 0; k < n; ++k) {
                const std::uint16_t r = idx[k];
                if (r >= numRegions || namedBy[r] == m + 1u)
                    continue;
                namedBy[r] = m + 1u;
                masks.push_back(RegionMeshMask{r, m, at.unit, 0u, declared});
            }
        }
    }
    std::sort(masks.begin(), masks.end(), regionMajor);
    const std::size_t newNumSplitMaps = masks.size();
    reportDroppedPastRig(report, setName.text, "joints", "affiliations", droppedJoints);
    reportDroppedPastRig(report, setName.text, "meshes", "vertex affiliations", droppedMeshes);
    if (!shortTables.empty()) {
        const auto note = impl::makeString("mixRegionSet \"", 14u, alloc) + setName.text +
                          "\": vertex tables short of their mesh, masked at its count, the vertices past each table "
                          "affiliated with no region: " +
                          shortTables;
        addNote(report, Report::Code::RAFVertexTableShortOfMesh, note.c_str());
    }

    // Assign the owning set (append to the set id-table); its regions sit
    // at chunk 0, active at LOD 0.
    n2io::PersistentId setPid;
    {
        auto sets = fragment.mixRegionSets();
        auto ids = sets.ids();
        auto names = sets.names();
        const auto base = static_cast<std::uint32_t>(ids.length());
        if (!ids.resize(base + 1u))
            return passRefused("authorRAFSet", "assigning the mix region set's id");
        if (!names.resize(base + 1u))
            return passRefused("authorRAFSet", "shaping the mix region set names");
        // The set's name, the split maps' and the regions' are sized and
        // copied in place: written through writeStringToBuffer they cost the
        // suite's RAF import 0.08 percent more instructions (callgrind).
        auto nb = names[base];
        if (!nb.resize(static_cast<n2io::LengthType>(setName.length)))
            return passRefused("authorRAFSet", "authoring the mix region set's name");
        std::memcpy(nb.data(), setName.text, setName.length);
        setPid = fragment.mixRegionSets().ids()[base];
    }

    // Append the split-map identity table (names = owning region's name), then
    // snapshot the freshly minted PIDs in append order.
    auto smPids = impl::makeVec<n2io::PersistentId>(alloc);
    const auto smBase = static_cast<std::uint32_t>(fragment.splitMaps().ids().length());
    {
        auto sm = fragment.splitMaps();
        auto ids = sm.ids();
        auto names = sm.names();
        if (!ids.resize(smBase + static_cast<std::uint32_t>(newNumSplitMaps)))
            return passRefused("authorRAFSet", "assigning the split map ids");
        if (!names.resize(smBase + static_cast<std::uint32_t>(newNumSplitMaps)))
            return passRefused("authorRAFSet", "shaping the split map names");
        for (std::size_t s = 0; s < masks.size(); ++s) {
            const auto rn = reader.getRegionName(masks[s].region);
            auto nb = names[smBase + static_cast<std::uint32_t>(s)];
            if (!nb.resize(static_cast<n2io::LengthType>(rn.size())))
                return passRefused("authorRAFSet", "authoring a split map's name");
            if (rn.size() > 0u)
                std::memcpy(nb.data(), rn.data(), rn.size());
        }
    }
    smPids.reserve(newNumSplitMaps);
    {
        const auto ids = fragment.splitMaps().ids();
        for (std::uint32_t i = smBase; i < smBase + newNumSplitMaps; ++i)
            smPids.push_back(ids[i]);
    }

    // Append the split-map mask entries, one resize per chunk. Weights are
    // variable-size, so refetch the proxy each entry - the sub-array resize
    // can reallocate the unit - and the resize leaves each weight zero.
    {
        std::uint32_t chunkSpan = 1u;
        for (const auto& mask : masks) {
            const std::uint32_t end = mask.chunk + 1u;
            chunkSpan = chunkSpan > end ? chunkSpan : end;
        }
        pma::Vector<n2io::LengthType> entryOf(chunkSpan, 0u, alloc);
        for (const auto& mask : masks)
            ++entryOf[mask.chunk];
        for (std::uint32_t chunk = 0; chunk < chunkSpan; ++chunk) {
            if (entryOf[chunk] == 0u)
                continue;
            const auto base = asConst(fragment).splitMapMasks(chunk).masks().length();
            if (!fragment.splitMapMasks(chunk).masks().resize(base + entryOf[chunk]))
                return passRefused("authorRAFSet", "shaping the split map masks");
            entryOf[chunk] = base;
        }
        for (std::size_t s = 0; s < masks.size(); ++s) {
            const auto chunk = masks[s].chunk;
            masks[s].entry = entryOf[chunk]++;
            auto p = fragment.splitMapMasks(chunk).masks()[masks[s].entry];
            p.splitMapId() = smPids[s];
            p.meshId() = meshPid[masks[s].mesh];
            if (!p.weights().resize(static_cast<n2io::LengthType>(masks[s].numVertices)))
                return passRefused("authorRAFSet", "shaping a split map mask's weights");
        }
    }

    // Append the mix regions themselves, each pointing at the new set.
    {
        const auto base = static_cast<std::uint32_t>(asConst(fragment).mixRegions(0).ids().length());
        // Each structural step binds its own view, the row writes after the
        // column shape is final.
        if (!fragment.mixRegions(0).ids().resize(base + numRegions))
            return passRefused("authorRAFSet", "assigning the mix region ids");
        if (!fragment.mixRegions(0).names().resize(base + numRegions))
            return passRefused("authorRAFSet", "shaping the mix region names");
        if (!fragment.mixRegions(0).jointIds().resize(base + numRegions))
            return passRefused("authorRAFSet", "shaping the mix region joint lists");
        if (!fragment.mixRegions(0).jointWeights().resize(base + numRegions))
            return passRefused("authorRAFSet", "shaping the mix region joint weight lists");
        if (!fragment.mixRegions(0).splitMapIds().resize(base + numRegions))
            return passRefused("authorRAFSet", "shaping the mix region split map lists");
        if (!fragment.mixRegions(0).mixRegionSetIds().resize(base + numRegions))
            return passRefused("authorRAFSet", "shaping the mix region set ids");
        auto mr = fragment.mixRegions(0);
        auto names = mr.names();
        auto jointIds = mr.jointIds();
        auto jointWeights = mr.jointWeights();
        auto splitMapIds = mr.splitMapIds();
        auto mixRegionSetIds = mr.mixRegionSetIds();

        std::uint32_t smFlat = 0;
        for (std::uint16_t r = 0; r < numRegions; ++r) {
            const std::uint32_t row = base + r;
            mixRegionSetIds[row] = setPid;

            const auto rn = reader.getRegionName(r);
            auto nb = names[row];
            if (!nb.resize(static_cast<n2io::LengthType>(rn.size())))
                return passRefused("authorRAFSet", "authoring a mix region's name");
            if (rn.size() > 0u)
                std::memcpy(nb.data(), rn.data(), rn.size());

            const auto& js = regionJointIds[r];
            auto jrow = jointIds[row];
            if (!jrow.resize(static_cast<n2io::LengthType>(js.size())))
                return passRefused("authorRAFSet", "shaping a mix region's joint list");
            for (std::size_t k = 0; k < js.size(); ++k)
                jrow[static_cast<std::uint32_t>(k)] = js[k];

            const auto& jw = regionJointWeights[r];
            // jointWeights is ParallelTo<JointIds>: jrow's resize sized this
            // row.
            auto wrow = jointWeights[row];
            for (std::size_t k = 0; k < jw.size(); ++k)
                wrow[static_cast<std::uint32_t>(k)] = jw[k];

            std::size_t numSms = 0;
            while (smFlat + numSms < masks.size() && masks[smFlat + numSms].region == r)
                ++numSms;
            auto srow = splitMapIds[row];
            if (!srow.resize(static_cast<n2io::LengthType>(numSms)))
                return passRefused("authorRAFSet", "shaping a mix region's split map list");
            for (std::size_t k = 0; k < numSms; ++k)
                srow[static_cast<std::uint32_t>(k)] = smPids[smFlat + k];
            smFlat += static_cast<std::uint32_t>(numSms);
        }
    }

    // The affiliations land in the masks mesh by mesh, as the RAF lists
    // them, a region a vertex lists more than once as the sum RAF's consumers
    // read; no structural step follows, so the views of a mesh's masks hold.
    std::sort(masks.begin(), masks.end(), meshMajor);
    using Weights = decltype(fragment.splitMapMasks(0).masks()[0].weights());
    auto weights = impl::makeVec<Weights>(alloc);
    for (auto first = masks.begin(); first != masks.end();) {
        const std::uint16_t m = first->mesh;
        const auto chunk = first->chunk;
        weights.clear();
        auto last = first;
        for (; last != masks.end() && last->mesh == m; ++last)
            weights.push_back(fragment.splitMapMasks(chunk).masks()[last->entry].weights());
        const std::uint32_t numVtx = reader.getVertexCount(m);
        for (std::uint32_t v = 0; v < numVtx; ++v) {
            const auto idx = reader.getVertexRegionIndices(m, v);
            const auto wts = reader.getVertexRegionAffiliation(m, v);
            const std::size_t n = std::min(idx.size(), wts.size());
            for (std::size_t k = 0; k < n; ++k) {
                const std::uint16_t r = idx[k];
                if (r >= numRegions)
                    continue;
                const auto mask = std::lower_bound(first, last, RegionMeshMask{r, m, 0u, 0u, 0u}, meshMajor);
                weights[static_cast<std::size_t>(mask - first)][v] += wts[k];
            }
        }
        first = last;
    }
    return true;
}
N2IO_IGNORE_USELESS_CAST_POP

// Whether `set` is a mix region set the fragment holds.
bool namesHeldSet(const dna3::Fragment& fragment, n2io::PersistentId set) {
    const auto sets = fragment.mixRegionSets().ids();
    for (n2io::LengthType i = 0u; i < sets.length(); ++i) {
        if (sets[i] == set) {
            return true;
        }
    }
    return false;
}

// One entry of `code` on a mix region: `head`, the region's name quoted by
// its first 128 characters, then `fact` formatted with `a` and `b` - each a
// %llu it reads, in order.
void addRegionNote(Report& report,
                   Report::Code code,
                   const char* head,
                   av::ConstArrayView<char> name,
                   const char* fact,
                   unsigned long long a = 0u,
                   unsigned long long b = 0u) {
    char stated[224];
    std::snprintf(stated, sizeof(stated), fact, a, b);
    char note[400];
    std::snprintf(note,
                  sizeof(note),
                  "%s \"%.*s\": %s",
                  head,
                  impl::printedLength<128>(name.size()),
                  name.data() != nullptr ? name.data() : "",
                  stated);
    addNote(report, code, note);
}

// Whether a region list of `length` fits the 16-bit length RAF's writer
// takes, past which it would write a wrapped one; false is reported as the
// export's refusal, of the list of vertex `vertex` of mesh `owner`, or of
// joint `owner` where `vertex` is null.
bool regionListFits(std::size_t length, std::uint16_t owner, const std::uint32_t* vertex) {
    if (length <= kIndexListSpan) {
        return true;
    }
    char of[48];
    if (vertex != nullptr) {
        std::snprintf(of, sizeof(of), "vertex %u of mesh %u", *vertex, static_cast<unsigned>(owner));
    } else {
        std::snprintf(of, sizeof(of), "joint %u", static_cast<unsigned>(owner));
    }
    std::fprintf(stderr,
                 "exportRAFStream: %s lists %zu region affiliations, past the %u RAF's writer takes; the export refuses\n",
                 of,
                 length,
                 static_cast<unsigned>(kIndexListSpan));
    return false;
}

// Write one MixRegionSet through a RAF writer - the inverse transpose of
// authorRAFSet: each region's (jointIds, jointWeights) scatter into per-joint
// region lists, its split-map masks into per-mesh per-vertex lists (a zero mask
// weight reads as unaffiliated, matching the forward pass's dense zero-fill).
// False, reported, if the fragment's unit span exceeds the chunk index, if
// setIndex is past the fragment's sets, or if the set holds more regions, the
// rig more joints or meshes, or a joint or vertex more region affiliations,
// than RAF's 16-bit count names.
// Of a malformed fragment's name, joint or split map column short of the
// ids, a region holds no entry: no name, no list.
bool writeRAFSet(const dna3::Fragment& fragment,
                 std::uint16_t setIndex,
                 raf::RegionAffiliationWriter& writer,
                 Report& report,
                 const pma::PolyAllocator<char>& alloc) {
    if (!unitSpanGate("exportRAFStream", "export", fragment)) {
        return false;
    }
    const auto sets = fragment.mixRegionSets();
    const auto setIdTable = sets.ids();
    const auto setsHeld = setIdTable.length();
    if (setIndex >= setsHeld) {
        std::fprintf(stderr,
                     "exportRAFStream: set index %u names no mix region set, the fragment holds %llu; the export refuses\n",
                     static_cast<unsigned>(setIndex),
                     static_cast<unsigned long long>(setsHeld));
        return false;
    }
    const auto setPid = setIdTable[setIndex];

    const n2io::UnitId chunks = chunkSpanOf(fragment);
    const auto jointPid = gatherPidsByGlobal([&](std::uint32_t L) { return fragment.joints(L); }, chunks, alloc);
    const auto meshPid = gatherPidsByGlobal([&](std::uint32_t L) { return fragment.meshes(L); }, chunks, alloc);
    if (!numObjectsGate("exportRAFStream", "export", "rig", "joints", jointPid.size()) ||
        !numObjectsGate("exportRAFStream", "export", "rig", "meshes", meshPid.size())) {
        return false;
    }
    // Keyed by the whole id: a null or dangling reference resolves to none.
    const auto jointToGlobal = pidToFormatIdx(jointPid, alloc);
    const auto meshToGlobal = pidToFormatIdx(meshPid, alloc);
    const auto meshSlots = objectSlots(fragment, dna3::objects::Mesh, alloc);

    const auto mr = fragment.mixRegions(0);
    const auto regionSetIds = mr.mixRegionSetIds();
    const auto regionNames = mr.names();
    const auto regionJointIds = mr.jointIds();
    const auto regionJointWeights = mr.jointWeights();
    const auto regionSplitMapIds = mr.splitMapIds();
    const auto numRegionRows = mr.ids().length();

    // Fragment mix-region rows owned by the chosen set, in row order; a row's
    // position in this list is its RAF region index. A row naming no set the
    // fragment holds is dropped, reported; one of another set is no subject.
    auto regionRows = impl::makeVec<std::uint32_t>(alloc);
    for (std::uint32_t g = 0; g < numRegionRows; ++g) {
        // A row past the set column names no set, whatever id the set table
        // holds: setListsSplitMap reads the column the same way.
        const bool listed = g < regionSetIds.length();
        if (listed && regionSetIds[g] == setPid) {
            regionRows.push_back(g);
        } else if (!listed || !namesHeldSet(fragment, regionSetIds[g])) {
            const auto nm = entryAt(regionNames, g, n2io::Buffer<const char>{});
            N2IO_IGNORE_USELESS_CAST_PUSH
            const av::ConstArrayView<char> name{nm.data(), static_cast<std::size_t>(nm.length())};
            N2IO_IGNORE_USELESS_CAST_POP
            addRegionNote(report,
                          Report::Code::MixRegionNamesNoSet,
                          "mixRegion",
                          name,
                          "names no region-affiliation set, so RAF drops it");
        }
    }
    if (!numObjectsGate("exportRAFStream", "export", "set", "regions", regionRows.size()))
        return false;
    const auto numRegions = static_cast<std::uint16_t>(regionRows.size());

    // Every mask entry (chunk, index) by splitMapId, in chunk order: a split
    // map masks each mesh it covers in its own entry, and a region's
    // splitMapIds reach every one of them.
    struct MaskSlot {
        n2io::PersistentId splitMap;
        n2io::UnitId chunk;
        std::uint32_t index;
    };
    auto maskSlots = impl::makeVec<MaskSlot>(alloc);
    for (std::uint32_t chunk = 0; chunk < fragment.unitIdSpan(); ++chunk) {
        const auto maskProxies = fragment.splitMapMasks(chunk).masks();
        for (std::uint32_t i = 0; i < maskProxies.length(); ++i)
            maskSlots.push_back(MaskSlot{maskProxies[i].splitMapId(), chunk, i});
    }
    const auto slotBefore = [](const MaskSlot& lhs, const MaskSlot& rhs) {
        if (lhs.splitMap.hi != rhs.splitMap.hi)
            return lhs.splitMap.hi < rhs.splitMap.hi;
        if (lhs.splitMap.lo != rhs.splitMap.lo)
            return lhs.splitMap.lo < rhs.splitMap.lo;
        if (lhs.chunk != rhs.chunk)
            return lhs.chunk < rhs.chunk;
        return lhs.index < rhs.index;
    };
    std::sort(maskSlots.begin(), maskSlots.end(), slotBefore);

    // Joint-major accumulators (keyed by global joint index).
    using JointListsMap = std::unordered_map<std::uint16_t,
                                             pma::Vector<std::uint16_t>,
                                             std::hash<std::uint16_t>,
                                             std::equal_to<std::uint16_t>,
                                             pma::PolyAllocator<std::pair<const std::uint16_t, pma::Vector<std::uint16_t>>>>;
    using JointAffilMap = std::unordered_map<std::uint16_t,
                                             pma::Vector<float>,
                                             std::hash<std::uint16_t>,
                                             std::equal_to<std::uint16_t>,
                                             pma::PolyAllocator<std::pair<const std::uint16_t, pma::Vector<float>>>>;
    auto jointRegions = impl::makeHashed<JointListsMap>(alloc);
    auto jointAffil = impl::makeHashed<JointAffilMap>(alloc);

    // Vertex-major accumulators (keyed by global mesh index, one slot / vertex).
    struct VertexAffiliation {
        pma::Vector<std::uint16_t> regions;
        pma::Vector<float> weights;

        using allocator_type = pma::PolyAllocator<char>;

        explicit VertexAffiliation(const allocator_type& alloc) :
            regions{alloc},
            weights{alloc} {
        }

        VertexAffiliation(const VertexAffiliation& other, const allocator_type& alloc) :
            regions{other.regions, alloc},
            weights{other.weights, alloc} {
        }

        VertexAffiliation(VertexAffiliation&& other, const allocator_type& alloc) :
            regions{std::move(other.regions), alloc},
            weights{std::move(other.weights), alloc} {
        }
    };
    using MeshVertsMap = std::unordered_map<std::uint16_t,
                                            pma::Vector<VertexAffiliation>,
                                            std::hash<std::uint16_t>,
                                            std::equal_to<std::uint16_t>,
                                            pma::PolyAllocator<std::pair<const std::uint16_t, pma::Vector<VertexAffiliation>>>>;
    auto meshVerts = impl::makeHashed<MeshVertsMap>(alloc);

    impl::sizeLegacyTable<std::uint16_t>(numRegions, [&](std::uint16_t last) { writer.setRegionName(last, ""); });
    for (std::uint16_t r = 0; r < numRegions; ++r) {
        const std::uint32_t row = regionRows[r];

        const auto nm = entryAt(regionNames, row, n2io::Buffer<const char>{});
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto name = impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        writer.setRegionName(r, name.c_str());
        char head[24];
        std::snprintf(head, sizeof(head), "region %u", static_cast<unsigned>(r));
        const av::ConstArrayView<char> quoted{name.c_str(), name.size()};

        const auto jids = entryAt(regionJointIds, row, n2io::Buffer<const n2io::PersistentId>{});
        const auto jwts = entryAt(regionJointWeights, row, n2io::Buffer<const float>{});
        // RAF pairs weight k with joint k: of a malformed fragment's two rows
        // sized apart the common prefix is written, reported.
        if (jids.length() != jwts.length()) {
            addRegionNote(report,
                          Report::Code::ParallelColumnsSizedApart,
                          head,
                          quoted,
                          "malformed fragment - jointIds (%llu) and jointWeights (%llu) sized apart; exporting the common "
                          "prefix",
                          jids.length(),
                          jwts.length());
        }
        const auto paired = std::min(jids.length(), jwts.length());
        std::uint32_t unresolved = 0u;
        for (std::uint32_t k = 0; k < paired; ++k) {
            const auto it = jointToGlobal.find(jids[k]);
            if (it == jointToGlobal.end()) {
                ++unresolved;
                continue;
            }
            jointRegions[it->second].push_back(r);
            jointAffil[it->second].push_back(jwts[k]);
        }
        if (unresolved != 0u) {
            addRegionNote(report,
                          Report::Code::ReferencesNameNoExportedObject,
                          head,
                          quoted,
                          "%llu joint reference(s) name no joint RAF exports; dropped with their weights",
                          unresolved);
        }

        const auto sids = entryAt(regionSplitMapIds, row, n2io::Buffer<const n2io::PersistentId>{});
        std::uint32_t unmasked = 0u;
        for (std::uint32_t s = 0; s < sids.length(); ++s) {
            const MaskSlot first{sids[s], 0u, 0u};
            const auto masked = std::lower_bound(maskSlots.begin(), maskSlots.end(), first, slotBefore);
            if (masked == maskSlots.end() || !(masked->splitMap == first.splitMap)) {
                ++unmasked;
            }
            for (auto slot = masked; slot != maskSlots.end() && slot->splitMap == first.splitMap; ++slot) {
                const auto p = fragment.splitMapMasks(slot->chunk).masks()[slot->index];
                const auto meshIt = meshToGlobal.find(p.meshId());
                if (meshIt == meshToGlobal.end()) {
                    addRegionNote(report,
                                  Report::Code::SplitMapMaskNamesNoExportedMesh,
                                  head,
                                  quoted,
                                  "chunk %llu mask %llu names a mesh RAF does not export; the mask is dropped",
                                  slot->chunk,
                                  slot->index);
                    continue;
                }
                const std::uint16_t mg = meshIt->second;
                const auto w = p.weights();
                auto& verts = meshVerts[mg];
                if (verts.size() < w.length()) {
                    N2IO_IGNORE_USELESS_CAST_PUSH
                    verts.resize(static_cast<std::size_t>(w.length()));
                    N2IO_IGNORE_USELESS_CAST_POP
                }
                for (std::uint32_t v = 0; v < w.length(); ++v) {
                    if (w[v] != 0.0f) {
                        verts[v].regions.push_back(r);
                        verts[v].weights.push_back(w[v]);
                    }
                }
            }
        }
        // RAF states a split map by its masks alone: a reference reaching
        // none - null, dangling, or a split map of no mask - is dropped.
        if (unmasked != 0u) {
            addRegionNote(report,
                          Report::Code::ReferencesNameNoExportedObject,
                          head,
                          quoted,
                          "%llu split map reference(s) reach no mask RAF holds; dropped",
                          unmasked);
        }
    }

    // RAF sizes a table from the highest index written and leaves every index
    // skipped below it an empty entry, so the last entry of each table is
    // written even when no region affiliates it.
    impl::sizeLegacyTable<std::uint16_t>(jointPid.size(),
                                         [&](std::uint16_t last) { writer.setJointRegionIndices(last, nullptr, 0u); });
    impl::sizeLegacyTable<std::uint16_t>(meshPid.size(), [&](std::uint16_t last) {
        writer.setVertexRegionIndices(last, 0u, nullptr, 0u);
        writer.clearVertexAffiliations(last);
    });
    for (std::size_t mg = 0; mg < meshPid.size(); ++mg) {
        const auto stored = meshSlots.find(meshPid[mg]);
        const std::uint32_t declared =
            stored != meshSlots.end() ? storedMeshTopology(fragment, stored->second.unit, stored->second.slot).numVertices : 0u;
        impl::sizeLegacyTable<std::uint32_t>(
            rafVertexTableLength(fragment, setPid, meshPid[mg], declared),
            [&](std::uint32_t last) { writer.setVertexRegionIndices(static_cast<std::uint16_t>(mg), last, nullptr, 0u); });
    }
    for (const auto& jr : jointRegions) {
        const std::uint16_t jg = jr.first;
        const auto& regs = jr.second;
        const auto& wts = jointAffil[jg];
        if (!regionListFits(regs.size(), jg, nullptr))
            return false;
        writer.setJointRegionIndices(jg, regs.data(), static_cast<std::uint16_t>(regs.size()));
        writer.setJointRegionAffiliation(jg, wts.data(), static_cast<std::uint16_t>(wts.size()));
    }

    for (const auto& mv : meshVerts) {
        const std::uint16_t mg = mv.first;
        const auto& verts = mv.second;
        for (std::uint32_t v = 0; v < verts.size(); ++v) {
            if (verts[v].regions.empty())
                continue;
            if (!regionListFits(verts[v].regions.size(), mg, &v))
                return false;
            writer.setVertexRegionIndices(mg, v, verts[v].regions.data(), static_cast<std::uint16_t>(verts[v].regions.size()));
            writer.setVertexRegionAffiliation(mg,
                                              v,
                                              verts[v].weights.data(),
                                              static_cast<std::uint16_t>(verts[v].weights.size()));
        }
    }

    return true;
}

}  // namespace

bool importRAFBytes(av::ConstArrayView<char> rafBytes,
                    dna3::Fragment* fragment,
                    Report* report,
                    const ImportConfig* config,
                    pma::MemoryResource* memRes) {
    if (fragment == nullptr) {
        std::fprintf(stderr, "importRAFBytes: no fragment; the import refuses\n");
        return false;
    }
    if (!importConfigGate("importRAFBytes", config) || !importTargetGate("importRAFBytes", *fragment)) {
        return false;
    }
    const RAFTableLengths lengths = rafTableLengths(rafBytes);
    if (!numObjectsGate("importRAFBytes", "import", "RAF", "meshes", lengths.meshes) ||
        !numObjectsGate("importRAFBytes", "import", "RAF", "joints", lengths.joints) ||
        !numObjectsGate("importRAFBytes", "import", "RAF", "regions", lengths.regions)) {
        return false;
    }
    if (lengths.ended) {
        std::fprintf(stderr, "importRAFBytes: the RAF's bytes end inside its tables; the import refuses\n");
        return false;
    }
    if (lengths.unclosed) {
        std::fprintf(stderr, "importRAFBytes: the RAF does not close with its end signature; the import refuses\n");
        return false;
    }
    const pma::PolyAllocator<char> alloc{memRes};
    if (!conversionGated(*fragment, "importRAFBytes", "import")) {
        return false;
    }
    if (!unitSpanGate("importRAFBytes", "import", *fragment)) {
        return false;
    }
    const auto formatExtension = attachFormatExtension(*fragment, memRes);
    auto stream = pma::makeScoped<trio::MemoryStream>(memRes);
    stream->write(rafBytes.data(), rafBytes.size());
    stream->seek(0);
    auto reader = pma::makeScoped<raf::RegionAffiliationBinaryStreamReader>(stream.get(), memRes);
    reader->read();
    if (!sc::Status::isOk())
        return false;

    auto snapshot = pma::makeScoped<trio::MemoryStream>(memRes);
    if (fragment->save(snapshot.get()).status != dna3::Status::Ok) {
        passRefused("importRAFBytes", "capturing the fragment");
        return false;
    }
    Report ownReport{memRes};
    Report& out = report != nullptr ? *report : ownReport;
    const std::size_t recorded = out.length();
    // A fragment stating no LOD (resolveNumLODs), its chunk 0 stating none
    // or no chunk stated at all, takes the standard sets of one LOD:
    // mixRegions at unit 0 is then active at LOD 0 and each mask at its
    // mesh's chunk. A fragment stating LODs keeps its sets.
    if ((resolveNumLODs(asConst(*fragment)) == 0u && dna3algo::setLODRanges(fragment, 1u).status != dna3algo::Status::Ok) ||
        !authorRAFSet(*reader, *fragment, out, alloc) ||
        // A joint a region weights is active at the LOD the region is;
        // RAF imports no joint list.
        impl::authorDriverActivity(*fragment, nullptr, out, alloc) != impl::DriverVerdict::Applied ||
        !pruneFormatUnits(*fragment, alloc) || !runImportPasses(*fragment, config, out, memRes)) {
        ReportAccess::withdrawFrom(out, recorded);
        snapshot->seek(0);
        if (!fragment->load(snapshot.get()).supported()) {
            std::fprintf(stderr,
                         "importRAFBytes: reloading the capture refused after a pass did; the fragment is unusable and "
                         "must be discarded\n");
        }
        return false;
    }
    return true;
}

namespace {

Payload dna3FragmentToRAFStream(const dna3::Fragment& fragment,
                                Report* callerReport,
                                const ExportConfig* config,
                                pma::MemoryResource* memRes) {
    Report ownReport{memRes};
    Report& report = callerReport != nullptr ? *callerReport : ownReport;
    const pma::PolyAllocator<char> alloc{memRes};
    const ExportConfig settings = config != nullptr ? *config : ExportConfig{};
    auto stream = pma::makeScoped<trio::MemoryStream>(memRes);
    auto writer = pma::makeScoped<raf::RegionAffiliationBinaryStreamWriter>(stream.get(), memRes);
    if (!writeRAFSet(fragment, settings.setIndex, *writer, report, alloc))
        return {};
    writer->write();
    return stream;
}

// RAF names no set: the written set's name, where it is not empty, is
// dropped; a set the export does not write is no subject of it.
bool isUnwrittenSetName(const ExportChoices& choices,
                        const dna3::Fragment&,
                        n2io::UnitKey,
                        n2io::LengthType slot,
                        av::ConstArrayView<char> bytes) {
    return slot != choices.writtenSet || bytes.size() == 0u;
}

const Restored kSetNameRestored{nullptr, 0u, isUnwrittenSetName};

// RAF states a mesh's vertex count by its vertex table's length alone.
bool isWrittenNumVertices(const ExportChoices& choices,
                          const dna3::Fragment& fragment,
                          n2io::UnitKey unit,
                          n2io::LengthType slot,
                          av::ConstArrayView<char>) {
    const auto ids = fragment.meshes(unit.id).ids();
    const auto sets = fragment.mixRegionSets().ids();
    if (slot >= ids.length() || choices.writtenSet >= sets.length()) {
        return false;
    }
    const std::uint32_t declared = storedMeshTopology(fragment, unit.id, slot).numVertices;
    return rafVertexTableLength(fragment, sets[choices.writtenSet], ids[slot], declared) == declared;
}

const Restored kRAFNumVerticesRestored{nullptr, 0u, isWrittenNumVertices};

// RAF holds a mask as the affiliations of the regions listing its split map:
// one no region of unit 0 naming a held set lists is written nowhere; one a
// region of a set the export does not write lists is no subject of it.
bool isListedMask(const ExportChoices&,
                  const dna3::Fragment& fragment,
                  n2io::UnitKey unit,
                  n2io::LengthType slot,
                  av::ConstArrayView<char>) {
    const auto masks = fragment.splitMapMasks(unit.id).masks();
    if (slot >= masks.length()) {
        return false;
    }
    const n2io::PersistentId splitMap = masks[slot].splitMapId();
    const auto sets = fragment.mixRegionSets().ids();
    for (n2io::LengthType i = 0u; i < sets.length(); ++i) {
        if (setListsSplitMap(fragment, sets[i], splitMap)) {
            return true;
        }
    }
    return false;
}

const Restored kListedMaskRestored{nullptr, 0u, isListedMask};

}  // namespace

const HeldColumn kRAFHeld[] = {
    {dna3::units::fragmentMetadata, "nextOrdinalByObjectType", nullptr},  // the fragment's ordinal counters: no datum of the rig
    {dna3::units::jointIdTable, "slotMap", nullptr},
    {dna3::units::jointIdTable, "names", &kUnheld},
    {dna3::units::jointIdTable, "parentIds", &kUnheld},
    {dna3::units::jointIdTable, "neutralTranslations", &kUnheld},
    {dna3::units::jointIdTable, "neutralRotations", &kUnheld},
    {dna3::units::jointIdTable, "neutralScales", &kUnheld},
    {dna3::units::jointIdTable, "neutralTranslationAttributes", &kUnheld},
    {dna3::units::jointIdTable, "neutralRotationAttributes", &kUnheld},
    {dna3::units::jointIdTable, "neutralScaleAttributes", &kUnheld},
    {dna3::units::meshIdTable, "slotMap", nullptr},
    {dna3::units::meshIdTable, "numVertices", &kRAFNumVerticesRestored},
    {dna3::units::meshIdTable, "names", &kUnheld},
    {dna3::units::meshIdTable, "flags", &kUnheld},
    {dna3::units::meshIdTable, "numUVs", &kUnheld},
    {dna3::units::meshIdTable, "numFaces", &kUnheld},
    {dna3::units::meshIdTable, "maxInfluencesPerVertex", &kUnheld},
    {dna3::units::splitMapMask, "entries", &kListedMaskRestored},
    {dna3::units::mixRegionIdTable, "slotMap", &kCarriedAtWrittenUnits},
    {dna3::units::mixRegionIdTable, "names", &kCarriedAtWrittenUnits},
    {dna3::units::mixRegionIdTable, "jointIds", &kCarriedAtWrittenUnits},
    {dna3::units::mixRegionIdTable, "jointWeights", &kCarriedAtWrittenUnits},
    {dna3::units::mixRegionIdTable, "splitMapIds", &kCarriedAtWrittenUnits},
    {dna3::units::mixRegionIdTable, "mixRegionSetIds", &kCarriedAtWrittenUnits},
    {dna3::units::mixRegionSetIdTable, "slotMap", nullptr},
    {dna3::units::mixRegionSetIdTable, "names", &kSetNameRestored},
    {dna3::units::descriptor, nullptr, nullptr},
    {dna3::units::deltaBlock, nullptr, nullptr},
    {dna3::units::guiControlIdTable, nullptr, nullptr},
    {dna3::units::guiIdTable, nullptr, nullptr},
    {dna3::units::guiToRawMapping, nullptr, nullptr},
    {dna3::units::rawControlIdTable, nullptr, nullptr},
    {dna3::units::blendShapeChannelIdTable, nullptr, nullptr},
    {dna3::units::meshBlendShapeChannelMapping, nullptr, nullptr},
    {dna3::units::animatedMapIdTable, nullptr, nullptr},
    {dna3::units::animatedMapMapping, nullptr, nullptr},
    {dna3::units::expressionIdTable, nullptr, nullptr},
    {dna3::units::expressionPhaseIdTable, nullptr, nullptr},
    {dna3::units::splitJointIdTable, nullptr, nullptr},
    {dna3::units::psdControlIdTable, nullptr, nullptr},
    {dna3::units::psdDefinitionIdTable, nullptr, nullptr},
    {dna3::units::meshGeometry, nullptr, nullptr},
    {dna3::units::meshSkin, nullptr, nullptr},
    {dna3::units::blendShapeTargets, nullptr, nullptr},
    {dna3::units::jointVisualMetadata, nullptr, nullptr},
    {dna3::units::jointSymmetry, nullptr, nullptr},
    {dna3::units::expressionPhaseMeshDeformation, nullptr, nullptr},
    {dna3::units::meshSymmetry, nullptr, nullptr},
    {dna3::units::splitMapIdTable, nullptr, nullptr},
    {dna3::units::textureMapTypeIdTable, nullptr, nullptr},
    {dna3::units::textureMapIdTable, nullptr, nullptr},
    {dna3::units::textureMaskIdTable, nullptr, nullptr},
    {dna3::units::shaderIdTable, nullptr, nullptr},
    {dna3::units::meshShaderAssignment, nullptr, nullptr},
    {dna3::units::twistIdTable, nullptr, nullptr},
    {dna3::units::swingIdTable, nullptr, nullptr},
    {dna3::units::transformConstraintIdTable, nullptr, nullptr},
    {dna3::units::directionConstraintIdTable, nullptr, nullptr},
    {dna3::units::rbfControlIdTable, nullptr, nullptr},
    {dna3::units::rbfPoseIdTable, nullptr, nullptr},
    {dna3::units::rbfSolverIdTable, nullptr, nullptr},
    {dna3::units::mlControlIdTable, nullptr, nullptr},
    {dna3::units::extensionControlIdTable, nullptr, nullptr},
    {dna3::units::mlNetwork, nullptr, nullptr},
    {dna3::units::mlGather, nullptr, nullptr},
    {dna3::units::mlWeightedSum, nullptr, nullptr},
    {dna3::units::mlControlScatter, nullptr, nullptr},
    {dna3::units::mlGraphIdTable, nullptr, nullptr},
    {dna3::units::mlOperationIdTable, nullptr, nullptr},
    {dna3::units::uvSetIdTable, nullptr, nullptr},
    {dna3::units::vocabularyIdTable, nullptr, nullptr},
    {dna3::units::partTypeIdTable, nullptr, nullptr},
    {dna3::units::partRoleIdTable, nullptr, nullptr},
    {dna3::units::partIdTable, nullptr, nullptr},
    {dna3::units::partMembers, nullptr, nullptr},
    {dna3::units::partMemberRoles, nullptr, nullptr},
    {dna3::units::compositionIdTable, nullptr, nullptr},
    {dna3::units::externalObjectIdTable, nullptr, nullptr},
    {dna3::units::deltaGroupIdTable, nullptr, nullptr},
    {dna3::units::meshRegionIdTable, nullptr, nullptr},
    {dna3::units::mlTransformScatter, nullptr, nullptr},
    {dna3::units::skinTransfer, nullptr, nullptr},
    {format::FormatSourceUnit::type(), nullptr, nullptr},
    {format::FormatOrderUnit::type(), nullptr, nullptr},
    {format::FormatNameUnit::type(), nullptr, nullptr},
    {format::FormatLODSetUnit::type(), nullptr, nullptr},
    {format::RDFMeshUnit::type(), nullptr, nullptr},
};

namespace {

// A label of its own: Format names the formats whose imports record entries
// of the conversion's units, and RAF's records none.
const char* rafLabel() {
    return "RAF";
}

ExportChoices rafExportChoices(const dna3::Fragment&, const ExportConfig& config, pma::MemoryResource*) {
    return ExportChoices{n2io::PersistentId{}, config.setIndex, 1u, false};
}

}  // namespace

const FragmentExport kRAFExport{"exportRAFStream",
                                rafLabel,
                                dna3FragmentToRAFStream,
                                kRAFHeld,
                                sizeof(kRAFHeld) / sizeof(kRAFHeld[0]),
                                rafExportChoices};

bool exportRAFStream(const dna3::Fragment& fragment,
                     dna3::BoundedIOStream* output,
                     Report* report,
                     const ExportConfig* config,
                     pma::MemoryResource* memRes) {
    return exportFragment(kRAFExport, fragment, output, report, config, memRes);
}

}  // namespace dna3tools
