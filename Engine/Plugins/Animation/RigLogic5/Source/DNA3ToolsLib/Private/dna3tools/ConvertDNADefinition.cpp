// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "dna3tools/DNAConversion.h"
#include "dna3tools/MergeGuard.h"
#include "dna3tools/ReportAccess.h"

#include <dna3algo/Objects.h>

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Views.h>
#include <dna3/types/Aliases.h>

#include <n2io/Macros.h>

#include <tdm/Vec.h>

#include <pma/TypeDefs.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3tools {

namespace {

// Mappings naming each DNA mesh; a mapping past the mesh count names none.
pma::Vector<std::uint32_t> meshBlendShapeChannelCountsOf(const dna::DefinitionReader& reader,
                                                         std::uint16_t numMeshes,
                                                         const pma::PolyAllocator<char>& alloc) {
    pma::Vector<std::uint32_t> numBlendShapeChannelsPerMesh(numMeshes, 0u, alloc);
    const std::uint16_t numMappings = reader.getMeshBlendShapeChannelMappingCount();
    for (std::uint16_t i = 0; i < numMappings; ++i) {
        const auto m = reader.getMeshBlendShapeChannelMapping(i);
        if (m.meshIndex < numMeshes)
            ++numBlendShapeChannelsPerMesh[m.meshIndex];
    }
    return numBlendShapeChannelsPerMesh;
}

// A legacy definition's channels are its LOD listing; the name table is one
// attribute column that may stop short of it (the reader answers the empty
// string past the table). A listed 0xFFFF has no count a uint16_t holds and
// stays a dropped list entry.
std::uint16_t numDNABlendShapeChannelsOf(const dna::DefinitionReader& reader, std::uint16_t numLODs) {
    std::uint32_t numBlendShapeChannels = reader.getBlendShapeChannelCount();
    for (std::uint16_t lod = 0; lod < numLODs; ++lod) {
        const auto idx = reader.getBlendShapeChannelIndicesForLOD(lod);
        for (std::size_t i = 0; i < idx.size(); ++i) {
            numBlendShapeChannels = std::max(numBlendShapeChannels, static_cast<std::uint32_t>(idx[i]) + 1u);
        }
    }
    return static_cast<std::uint16_t>(std::min<std::uint32_t>(numBlendShapeChannels, 0xFFFFu));
}

}  // namespace

PidVec dnaBlendShapeChannelPids(const dna::DefinitionReader& reader,
                                const dna3::Fragment& fragment,
                                const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numLODs = reader.getLODCount();
    const std::uint16_t numBlendShapeChannels = numDNABlendShapeChannelsOf(reader, numLODs);
    pma::Vector<std::int32_t> ownerLod(numBlendShapeChannels, -1, alloc);
    for (std::uint16_t lod = 0; lod < numLODs; ++lod) {
        const auto idx = reader.getBlendShapeChannelIndicesForLOD(lod);
        for (std::size_t i = 0; i < idx.size(); ++i) {
            const std::uint16_t g = idx[i];
            if (g >= numBlendShapeChannels) {
                continue;  // malformed list entry; count bounds the table
            }
            if (static_cast<std::int32_t>(lod) > ownerLod[g]) {
                ownerLod[g] = static_cast<std::int32_t>(lod);
            }
        }
    }
    pma::Vector<n2io::PersistentId> result(numBlendShapeChannels, n2io::PersistentId{}, alloc);
    pma::Vector<std::uint16_t> perLodCursor(static_cast<std::size_t>(numLODs) + 1u, 0, alloc);
    for (std::uint16_t g = 0; g < numBlendShapeChannels; ++g) {
        const std::uint16_t L = ownerLod[g] < 0 ? numLODs : static_cast<std::uint16_t>(ownerLod[g]);
        const auto ids = fragment.blendShapeChannels(L).ids();
        result[g] = ids[perLodCursor[L]];
        perLodCursor[L] = static_cast<std::uint16_t>(perLodCursor[L] + 1u);
    }
    return result;
}

bool dnaDefinitionToDNA3(const dna::Reader& reader,
                         dna3::Fragment& fragment,
                         Report& report,
                         const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numLODs = reader.getLODCount();

    // Read-only lookups go through the const view: the mutable typed accessors
    // auto-create units, stranding empty units at every queried LOD.
    const dna3::Fragment& cfrag = fragment;

    // Import-as-merge: every concern keys on its own table state, so a fresh
    // import is just the degenerate merge into empty tables.
    const n2io::UnitId unitIdSpan = unitIdSpanOf(fragment, numLODs);
    const bool jointsAuthored = countAcrossLods([&](std::uint32_t L) { return cfrag.joints(L); }, unitIdSpan) != 0u;

    if (!jointsAuthored) {
        const std::uint16_t numJoints = reader.getJointCount();

        // ownerLod[g] = highest LOD where joint `g` appears; joints in no LOD
        // are parked at virtual LOD kUnlistedLod (= numLODs), the chunk that
        // states no LOD, so they round-trip.
        const std::uint16_t kUnlistedLod = numLODs;
        const std::uint32_t kTotalLods = numLODs + 1u;
        const ChunkLODs chunks{cfrag, dna3::units::jointIdTable, alloc};
        if (!chunks.everyLODHasOwnerChunk()) {
            return passRefused("dnaDefinitionToDNA3", "placing the joints at the chunks stating their LODs");
        }
        pma::Vector<std::int32_t> ownerLod(numJoints, -1, alloc);
        for (std::uint16_t lod = 0; lod < numLODs; ++lod) {
            const auto idx = reader.getJointIndicesForLOD(lod);
            for (std::size_t i = 0; i < idx.size(); ++i) {
                const std::uint16_t g = idx[i];
                if (g >= numJoints) {
                    continue;  // malformed list entry; getJointCount() bounds the table
                }
                if (static_cast<std::int32_t>(lod) > ownerLod[g]) {
                    ownerLod[g] = static_cast<std::int32_t>(lod);
                }
            }
        }
        for (std::uint16_t g = 0; g < numJoints; ++g) {
            if (ownerLod[g] < 0) {
                ownerLod[g] = static_cast<std::int32_t>(kUnlistedLod);
            }
        }

        // Pass 1 assigns PIDs in DNA-g order so pid.ordinal(g) == g (reverse
        // recovers authoring order by sort-by-ordinal). Pass 2 needs all LODs'
        // ids in place first: parents may live at a coarser LOD than the child.
        pma::Vector<std::int32_t> globalToOwnerLod(numJoints, -1, alloc);
        pma::Vector<std::int32_t> globalToLocalSlot(numJoints, -1, alloc);
        pma::Vector<std::uint16_t> perLodLen(kTotalLods, 0, alloc);
        for (std::uint16_t g = 0; g < numJoints; ++g) {
            const auto L = static_cast<std::uint16_t>(ownerLod[g]);
            auto joints = fragment.joints(chunks.ownerChunkOf(L));
            const std::uint16_t slot = perLodLen[L];
            auto ids = joints.ids();
            if (!ids.resize(slot + 1u)) {  // assigns one id with the next ordinal (= g)
                return passRefused("dnaDefinitionToDNA3", "assigning a joint's id");
            }
            auto names = joints.names();
            if (!names.resize(slot + 1u)) {
                return passRefused("dnaDefinitionToDNA3", "authoring a joint's name");
            }
            if (!writeStringToBuffer(names[slot], reader.getJointName(g))) {
                return passRefused("dnaDefinitionToDNA3", "authoring a joint's name");
            }
            globalToOwnerLod[g] = static_cast<std::int32_t>(L);
            globalToLocalSlot[g] = static_cast<std::int32_t>(slot);
            perLodLen[L] = static_cast<std::uint16_t>(slot + 1u);
        }
        auto perLodGlobals = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);
        perLodGlobals.resize(kTotalLods);
        for (std::uint16_t g = 0; g < numJoints; ++g) {
            perLodGlobals[static_cast<std::size_t>(ownerLod[g])].push_back(g);
        }

        // Second pass: hierarchy + neutral T/R/S columns. Every unit id of
        // the axis gets its joints unit, an empty one where it places no
        // joint: the DNA export reads a fragment holding no unit of a LOD
        // as one loaded without it.
        for (std::uint32_t lod = 0; lod < kTotalLods; ++lod) {
            const auto& globals = perLodGlobals[lod];
            auto joints = fragment.joints(chunks.ownerChunkOf(lod));
            auto ids = joints.ids();

            auto parents = joints.parentIds();
            if (!parents.resize(static_cast<n2io::LengthType>(globals.size()))) {
                return passRefused("dnaDefinitionToDNA3", "shaping a LOD's joint parents");
            }
            for (std::size_t i = 0; i < globals.size(); ++i) {
                const std::uint16_t g = globals[i];
                const std::uint16_t pg = reader.getJointParentIndex(g);
                if (pg == g || pg >= numJoints || globalToOwnerLod[pg] < 0) {
                    parents[static_cast<std::uint32_t>(i)] = ids[static_cast<std::uint32_t>(i)];  // root self-edge
                    continue;
                }
                const auto parentLod = static_cast<std::uint32_t>(globalToOwnerLod[pg]);
                const auto parentSlot = static_cast<std::uint32_t>(globalToLocalSlot[pg]);
                const auto parentIds = fragment.joints(chunks.ownerChunkOf(parentLod)).ids();
                parents[static_cast<std::uint32_t>(i)] = parentIds[parentSlot];
            }

            // Holding multiple column buffers across each other's resize
            // strands stale offsets: snapshot first, then fill each column
            // in an isolated scope. The columns are already at the ids'
            // length - the ids resize grew the whole declared table.
            pma::Vector<tdm::fvec3> posv(globals.size(), tdm::fvec3{}, alloc);
            pma::Vector<tdm::fvec4> rotv(globals.size(), tdm::fvec4{}, alloc);
            for (std::size_t i = 0; i < globals.size(); ++i) {
                const std::uint16_t g = globals[i];
                const auto t = reader.getNeutralJointTranslation(g);
                const auto r = reader.getNeutralJointRotation(g);
                posv[i] = tdm::fvec3{t.x, t.y, t.z};
                rotv[i] = tdm::fvec4{r.x, r.y, r.z, 0.0f};
            }
            {
                auto neutralTranslations = joints.neutralTranslations();
                for (std::uint32_t k = 0; k < posv.size(); ++k)
                    neutralTranslations[k] = posv[k];
            }
            {
                auto neutralRotations = joints.neutralRotations();
                for (std::uint32_t k = 0; k < rotv.size(); ++k)
                    neutralRotations[k] = rotv[k];
            }
            {
                auto neutralScales = joints.neutralScales();
                for (std::uint32_t k = 0; k < neutralScales.length(); ++k)
                    neutralScales[k] = restoredNeutralScale();
            }
            // Canonical tags; the metadata pass re-marks a Quaternion-flagged
            // joint's rotation record.
            {
                auto tags = joints.neutralTranslationAttributes();
                if (!tags.resize(static_cast<n2io::LengthType>(globals.size()))) {
                    return passRefused("dnaDefinitionToDNA3", "shaping a LOD's neutral translation tags");
                }
                for (std::uint32_t k = 0; k < tags.length(); ++k)
                    tags[k] = canonicalTranslationTags();
            }
            {
                auto tags = joints.neutralRotationAttributes();
                if (!tags.resize(static_cast<n2io::LengthType>(globals.size()))) {
                    return passRefused("dnaDefinitionToDNA3", "shaping a LOD's neutral rotation tags");
                }
                for (std::uint32_t k = 0; k < tags.length(); ++k)
                    tags[k] = rotationTags(false);
            }
            {
                auto tags = joints.neutralScaleAttributes();
                if (!tags.resize(static_cast<n2io::LengthType>(globals.size()))) {
                    return passRefused("dnaDefinitionToDNA3", "shaping a LOD's neutral scale tags");
                }
                for (std::uint32_t k = 0; k < tags.length(); ++k)
                    tags[k] = restoredNeutralScaleAttributes();
            }
        }

        // DNA's joint listings where they deviate from the joints' placement.
        {
            auto jointSet = impl::makeVec<pma::Vector<n2io::UnitId>>(alloc);
            jointSet.resize(numJoints);
            for (std::uint16_t lod = 0; lod < numLODs; ++lod) {
                const auto idx = reader.getJointIndicesForLOD(lod);
                for (std::size_t i = 0; i < idx.size(); ++i) {
                    if (idx[i] >= numJoints) {
                        continue;
                    }
                    auto& set = jointSet[idx[i]];
                    if (set.empty() || set.back() != lod)
                        set.push_back(lod);  // ascending lod => sorted
                }
            }
            for (std::uint32_t lod = 0; lod < kTotalLods; ++lod) {
                const auto& globals = perLodGlobals[lod];
                for (std::size_t slot = 0; slot < globals.size(); ++slot) {
                    const auto pid = cfrag.joints(chunks.ownerChunkOf(lod)).ids()[slot];
                    if (!recordListing(fragment,
                                       Format::DNA,
                                       dna3::units::jointIdTable,
                                       chunks.ownerChunkOf(lod),
                                       numLODs,
                                       pid,
                                       jointSet[globals[slot]])) {
                        return passRefused("dnaDefinitionToDNA3", "recording DNA's LOD listing of a joint as its LOD set");
                    }
                }
            }
        }
    } else {
        // Merge (import-as-merge): joints already exist (authored
        // first by the RDF importer). Pair DNA's enumeration against them by
        // name first, leftovers by ordinal; canonical spellings stay (first
        // importer wins), DNA's deviating spellings go to DNA's format
        // names. RDF carries no neutral rest pose, so DNA is the only
        // source: enrich neutral T/R/S at the paired rows.
        const std::uint16_t numJoints = reader.getJointCount();
        const auto resolved = resolveExistingPids(
            cfrag,
            Format::DNA,
            dna3::objects::Joint,
            [&](std::uint32_t L) { return cfrag.joints(L); },
            numJoints,
            [&](std::uint16_t i) { return reader.getJointName(i); },
            alloc);
        const auto slots = objectSlots(cfrag, dna3::objects::Joint, alloc);
        // Fill the neutral columns on every populated chunk (identity scale;
        // the rotation tag Invalid until the metadata pass writes it). The
        // ids resize already grew the neutral columns to the ids' length.
        for (n2io::UnitId chunk = 0u; chunk < chunkSpanOf(cfrag); ++chunk) {
            const auto length = cfrag.joints(chunk).ids().length();
            if (length == 0u)
                continue;
            {
                auto scales = fragment.joints(chunk).neutralScales();
                for (std::uint32_t k = 0; k < scales.length(); ++k)
                    scales[k] = restoredNeutralScale();
            }
            {
                auto tags = fragment.joints(chunk).neutralTranslationAttributes();
                if (!tags.resize(static_cast<n2io::LengthType>(length))) {
                    return passRefused("dnaDefinitionToDNA3", "shaping a LOD's neutral translation tags");
                }
                for (std::uint32_t k = 0; k < tags.length(); ++k)
                    tags[k] = canonicalTranslationTags();
            }
            {
                auto tags = fragment.joints(chunk).neutralRotationAttributes();
                if (!tags.resize(static_cast<n2io::LengthType>(length))) {
                    return passRefused("dnaDefinitionToDNA3", "shaping a LOD's neutral rotation tags");
                }
                for (std::uint32_t k = 0; k < tags.length(); ++k)
                    tags[k] = rotationTags(false);
            }
            {
                auto tags = fragment.joints(chunk).neutralScaleAttributes();
                if (!tags.resize(static_cast<n2io::LengthType>(length))) {
                    return passRefused("dnaDefinitionToDNA3", "shaping a LOD's neutral scale tags");
                }
                for (std::uint32_t k = 0; k < tags.length(); ++k)
                    tags[k] = restoredNeutralScaleAttributes();
            }
        }
        for (std::uint16_t g = 0; g < numJoints; ++g) {
            const auto stored = slots.find(resolved[g]);
            if (stored == slots.end())
                continue;
            const auto L = stored->second.unit;
            const auto slot = static_cast<std::uint32_t>(stored->second.slot);
            const auto t = reader.getNeutralJointTranslation(g);
            const auto r = reader.getNeutralJointRotation(g);
            {
                auto pos = fragment.joints(L).neutralTranslations();
                pos[slot] = tdm::fvec3{t.x, t.y, t.z};
            }
            {
                auto rot = fragment.joints(L).neutralRotations();
                rot[slot] = tdm::fvec4{r.x, r.y, r.z, 0.0f};
            }
        }
        // The name record mutates the format-name unit: hold no joint buffers
        // across recordFormatName.
        for (std::uint16_t g = 0; g < numJoints; ++g) {
            const auto stored = slots.find(resolved[g]);
            if (stored == slots.end())
                continue;
            const auto nm = reader.getJointName(g);
            const auto cur = cfrag.joints(stored->second.unit).names()[stored->second.slot];
            const bool same = cur.length() == static_cast<n2io::LengthType>(nm.size()) &&
                              (nm.size() == 0u || std::memcmp(cur.data(), nm.data(), nm.size()) == 0);
            if (!same) {
                recordFormatName(fragment, Format::DNA, resolved[g], impl::makeString(nm.data(), nm.size(), alloc));
            }
        }

        // DNA's joint listings where they deviate from the paired rows.
        {
            auto dnaSet = impl::makeVec<pma::Vector<n2io::UnitId>>(alloc);
            dnaSet.resize(numJoints);
            for (std::uint16_t lod = 0; lod < numLODs; ++lod) {
                const auto idx = reader.getJointIndicesForLOD(lod);
                for (std::size_t i = 0; i < idx.size(); ++i) {
                    if (idx[i] >= numJoints) {
                        continue;
                    }
                    auto& set = dnaSet[idx[i]];
                    if (set.empty() || set.back() != lod) {
                        set.push_back(lod);  // ascending lod => sorted
                    }
                }
            }
            for (std::uint16_t g = 0; g < numJoints; ++g) {
                const auto stored = slots.find(resolved[g]);
                if (stored == slots.end()) {
                    continue;
                }
                if (!recordListing(fragment,
                                   Format::DNA,
                                   dna3::units::jointIdTable,
                                   stored->second.unit,
                                   numLODs,
                                   resolved[g],
                                   dnaSet[g])) {
                    std::fprintf(stderr,
                                 "dnaDefinitionToDNA3: recording DNA's LOD listing of joint %u as its LOD set refused; the "
                                 "import refuses\n",
                                 static_cast<unsigned>(g));
                    return false;
                }
            }
        }

        // GUI / raw control spellings: RDF authored the identities; DNA
        // enumerations that miss by name pair by ordinal and record DNA's
        // spelling as its format name (DNA carries no control values).
        {
            const auto byName =
                gatherNameToPidAcrossLods([&](std::uint32_t L) { return cfrag.guiControls(L); }, chunkSpanOf(cfrag), alloc);
            const std::uint16_t n = reader.getGUIControlCount();
            const auto pids = resolveExistingPids(
                cfrag,
                Format::DNA,
                dna3::objects::GUIControl,
                [&](std::uint32_t L) { return cfrag.guiControls(L); },
                n,
                [&](std::uint16_t i) { return reader.getGUIControlName(i); },
                alloc);
            for (std::uint16_t i = 0; i < n; ++i) {
                const auto nm = reader.getGUIControlName(i);
                if (byName.count(impl::makeString(nm.data(), nm.size(), alloc)) == 0u && !(pids[i] == n2io::PersistentId{})) {
                    recordFormatName(fragment, Format::DNA, pids[i], impl::makeString(nm.data(), nm.size(), alloc));
                }
            }
        }
        {
            const auto byName =
                gatherNameToPidAcrossLods([&](std::uint32_t L) { return cfrag.rawControls(L); }, chunkSpanOf(cfrag), alloc);
            const std::uint16_t n = reader.getRawControlCount();
            const auto pids = resolveExistingPids(
                cfrag,
                Format::DNA,
                dna3::objects::RawControl,
                [&](std::uint32_t L) { return cfrag.rawControls(L); },
                n,
                [&](std::uint16_t i) { return reader.getRawControlName(i); },
                alloc);
            for (std::uint16_t i = 0; i < n; ++i) {
                const auto nm = reader.getRawControlName(i);
                if (byName.count(impl::makeString(nm.data(), nm.size(), alloc)) == 0u && !(pids[i] == n2io::PersistentId{})) {
                    recordFormatName(fragment, Format::DNA, pids[i], impl::makeString(nm.data(), nm.size(), alloc));
                }
            }
        }
    }

    // The reader answers a joint past the neutral arrays it states with zeros,
    // which the fragment then states for that joint; nothing reads a neutral
    // transform stated past the joints.
    const std::size_t namedJoints = reader.getJointCount();
    const std::size_t statedTranslations = reader.getNeutralJointTranslationXs().size();
    const std::size_t statedRotations = reader.getNeutralJointRotationXs().size();
    if (statedTranslations != namedJoints || statedRotations != namedJoints) {
        const auto past = [](std::size_t length, std::size_t bound) { return length > bound ? length - bound : std::size_t{0}; };
        char note[400];
        std::snprintf(note,
                      sizeof(note),
                      "joints: malformed DNA - %zu joint(s) are named while %zu neutral translation(s) and %zu neutral "
                      "rotation(s) are stated; %zu translation(s) and %zu rotation(s) are filled with zero, %zu and %zu past "
                      "the joints are dropped",
                      namedJoints,
                      statedTranslations,
                      statedRotations,
                      past(namedJoints, statedTranslations),
                      past(namedJoints, statedRotations),
                      past(statedTranslations, namedJoints),
                      past(statedRotations, namedJoints));
        addNote(report, Report::Code::JointNeutralsSizedApartFromNames, note);
    }

    // Control identities are authored by dnaControlIdentitiesToDNA3, once each
    // at their owner LOD.

    const std::uint16_t namedChannels = reader.getBlendShapeChannelCount();
    const std::uint16_t listedChannels = numDNABlendShapeChannelsOf(reader, numLODs);
    const bool channelsAuthored = convertPerLodObjects(
        fragment,
        dna3::units::blendShapeChannelIdTable,
        numLODs,
        listedChannels,
        [&](std::uint16_t lod) { return reader.getBlendShapeChannelIndicesForLOD(lod); },
        [&](std::uint16_t i) { return reader.getBlendShapeChannelName(i); },
        [&](std::uint16_t chunk) { return fragment.blendShapeChannels(chunk); },
        "blendShapeChannels",
        report,
        alloc);
    if (!channelsAuthored) {
        return passRefused("dnaDefinitionToDNA3", "authoring the blend-shape channels");
    }
    if (listedChannels > namedChannels) {
        char note[224];
        std::snprintf(note,
                      sizeof(note),
                      "blendShapeChannels: malformed DNA - the name table names %u channel(s) while the LOD listing reaches "
                      "index %u; the %u channel(s) past the table are kept unnamed",
                      static_cast<unsigned>(namedChannels),
                      static_cast<unsigned>(listedChannels - 1u),
                      static_cast<unsigned>(listedChannels - namedChannels));
        addNote(report, Report::Code::BlendShapeChannelsListedPastNameTable, note);
    }

    // Animated maps (import-as-merge): a DNA map is the channel its name
    // "<texture map>.<mask>" spells when the rig holds the texture tables,
    // paired onto the stored channel of that binding, else the stored map
    // of its name; the rest are DNA's own, authored unbound and bound by
    // name with the stored ones once the enumeration is recorded. A paired
    // map keeps its placement here; where DNA's listing differs, DNA's set
    // goes to DNA's LOD sets (the DNA exporter applies it), and the driver
    // pass moves a map DNA's rows read past its placement.
    // The DNA enumeration recorded here is the DNA export's
    // membership + numbering.
    {
        const std::uint16_t numMaps = reader.getAnimatedMapCount();
        const std::uint16_t kUnlistedLod = numLODs;
        const std::uint32_t kTotalLods = numLODs + 1u;
        const bool texturesHeld = holdsTextureTables(cfrag);
        const auto textureMapOf = texturesHeld
                                      ? gatherNameToPidAcrossLods([&](std::uint32_t) { return cfrag.textureMaps(); }, 1u, alloc)
                                      : impl::makeHashed<NameToPid>(alloc);
        const auto maskOf = texturesHeld
                                ? gatherNameToPidAcrossLods([&](std::uint32_t) { return cfrag.textureMasks(); }, 1u, alloc)
                                : impl::makeHashed<NameToPid>(alloc);
        const auto byBinding =
            texturesHeld ? gatherAnimatedMapsByBinding(cfrag, alloc) : impl::makeHashed<AnimatedMapByBinding>(alloc);
        const auto byName =
            gatherNameToPidAcrossLods([&](std::uint32_t L) { return cfrag.animatedMaps(L); }, chunkSpanOf(cfrag), alloc);
        const auto slotOfMap = objectSlots(cfrag, dna3::objects::AnimatedMap, alloc);
        pma::Vector<std::int32_t> ownerLod(numMaps, -1, alloc);
        auto mapSet = impl::makeVec<pma::Vector<n2io::UnitId>>(alloc);
        mapSet.resize(numMaps);
        for (std::uint16_t lod = 0; lod < numLODs; ++lod) {
            const auto idx = reader.getAnimatedMapIndicesForLOD(lod);
            for (std::size_t i = 0; i < idx.size(); ++i) {
                const std::uint16_t g = idx[i];
                if (g >= numMaps) {
                    continue;  // malformed list entry; the map count bounds the table
                }
                if (static_cast<std::int32_t>(lod) > ownerLod[g]) {
                    ownerLod[g] = static_cast<std::int32_t>(lod);
                }
                auto& set = mapSet[g];
                if (set.empty() || set.back() != lod) {
                    set.push_back(lod);  // ascending lod => sorted
                }
            }
        }
        for (std::uint16_t g = 0; g < numMaps; ++g) {
            if (ownerLod[g] < 0) {
                ownerLod[g] = static_cast<std::int32_t>(kUnlistedLod);
            }
        }
        pma::Vector<n2io::LengthType> perLodLen(kTotalLods, 0u, alloc);
        for (std::uint32_t L = 0; L < kTotalLods; ++L) {
            perLodLen[L] = cfrag.animatedMaps(L).ids().length();
        }
        pma::Vector<n2io::PersistentId> dnaMapPids(numMaps, n2io::PersistentId{}, alloc);
        auto assignedPerChunk = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);  // DNA g per chunk, assignment order
        assignedPerChunk.resize(kTotalLods);
        for (std::uint16_t g = 0; g < numMaps; ++g) {
            const auto nm = reader.getAnimatedMapName(g);
            const auto binding =
                texturesHeld ? animatedMapBindingOfName(nm.data(), nm.size(), textureMapOf, maskOf, alloc) : AnimatedMapBinding{};
            n2io::PersistentId match{};
            if (isBound(binding)) {
                const auto it = byBinding.find(binding);
                if (it != byBinding.end()) {
                    match = it->second;
                }
            }
            if (match == n2io::PersistentId{}) {
                const auto it = byName.find(impl::makeString(nm.data(), nm.size(), alloc));
                if (it != byName.end()) {
                    match = it->second;
                }
            }
            if (!(match == n2io::PersistentId{})) {
                dnaMapPids[g] = match;  // shared row: existing presence wins
                const auto placed = slotOfMap.find(match);
                if (placed != slotOfMap.end()) {
                    if (!recordListing(fragment,
                                       Format::DNA,
                                       dna3::units::animatedMapIdTable,
                                       placed->second.unit,
                                       numLODs,
                                       match,
                                       mapSet[g])) {
                        std::fprintf(stderr,
                                     "dnaDefinitionToDNA3: recording DNA's LOD listing of animated map %u as its LOD set "
                                     "refused; the import refuses\n",
                                     static_cast<unsigned>(g));
                        return false;
                    }
                }
                continue;
            }
            const auto L = static_cast<std::uint16_t>(ownerLod[g]);
            const n2io::LengthType slot = perLodLen[L];
            if (!fragment.animatedMaps(L).ids().resize(slot + 1u)) {
                return passRefused("dnaDefinitionToDNA3", "assigning an animated map's id");
            }
            if (!fragment.animatedMaps(L).names().resize(slot + 1u)) {
                return passRefused("dnaDefinitionToDNA3", "authoring an animated map's name");
            }
            if (!fragment.animatedMaps(L).textureMapIds().resize(slot + 1u)) {
                return passRefused("dnaDefinitionToDNA3", "shaping an animated map's texture map cell");
            }
            if (!fragment.animatedMaps(L).textureMaskIds().resize(slot + 1u)) {
                return passRefused("dnaDefinitionToDNA3", "shaping an animated map's mask cell");
            }
            if (!writeStringToBuffer(fragment.animatedMaps(L).names()[slot], nm)) {
                return passRefused("dnaDefinitionToDNA3", "authoring an animated map's name");
            }
            fragment.animatedMaps(L).textureMapIds()[slot] = n2io::PersistentId{};
            fragment.animatedMaps(L).textureMaskIds()[slot] = n2io::PersistentId{};
            dnaMapPids[g] = cfrag.animatedMaps(static_cast<std::uint32_t>(L)).ids()[slot];
            perLodLen[L] = slot + 1u;
            assignedPerChunk[L].push_back(g);
        }
        for (std::uint32_t L = 0; L < kTotalLods; ++L) {
            const auto& assigned = assignedPerChunk[L];
            for (std::size_t k = 0; k < assigned.size(); ++k) {
                if (!recordListing(fragment,
                                   Format::DNA,
                                   dna3::units::animatedMapIdTable,
                                   L,
                                   numLODs,
                                   dnaMapPids[assigned[k]],
                                   mapSet[assigned[k]])) {
                    return passRefused("dnaDefinitionToDNA3", "recording DNA's LOD listing of an animated map as its LOD set");
                }
            }
        }
        if (recordFormatOrder(fragment, Format::DNA, dna3::objects::AnimatedMap, dnaMapPids) == n2io::kInvalidSlot) {
            return passRefused("dnaDefinitionToDNA3", "recording DNA's animated map order");
        }
        bindAnimatedMapsByName(fragment, report, alloc);
    }

    // Meshes: a first importer's mesh of the same name is DNA's mesh too
    // and must state DNA's topology and LOD listing; a DNA mesh without a
    // stored twin aborts the import. From empty, DNA assigns its meshes. The
    // DNA enumeration recorded here is BOTH the DNA-g -> pid mapping and
    // the DNA export's membership + numbering (other-format fragments fall
    // back to the ordinal walk over all meshes).
    {
        const std::uint16_t numMeshes = reader.getMeshCount();
        auto dnaMeshPids = impl::makeVec<n2io::PersistentId>(alloc);
        const ChunkLODs meshChunks{cfrag, dna3::units::meshIdTable, alloc};
        if (countAcrossLods([&](std::uint32_t L) { return cfrag.meshes(L); }, unitIdSpan) != 0u) {
            dnaMeshPids.assign(numMeshes, n2io::PersistentId{});
            pma::Vector<std::int32_t> ownerLod(numMeshes, -1, alloc);
            auto listedLods = impl::makeVec<pma::Vector<n2io::UnitId>>(alloc);
            listedLods.resize(numMeshes);
            gatherLegacyLodListing(
                numLODs,
                numMeshes,
                [&](std::uint16_t lod) { return reader.getMeshIndicesForLOD(lod); },
                ownerLod,
                &listedLods,
                "meshes",
                report);
            const auto numBlendShapeChannelsPerMesh = meshBlendShapeChannelCountsOf(reader, numMeshes, alloc);
            const n2io::ObjectType channel[] = {dna3::objects::BlendShapeChannel};
            const auto unnumberedChannels = unnumberedObjects(cfrag, Format::DNA, channel, alloc);
            const auto byName = gatherNameToPidAcrossLods([&](std::uint32_t L) { return cfrag.meshes(meshChunks.ownChunkOf(L)); },
                                                          numLODs + 1u,
                                                          alloc);
            const auto placementOf = objectSlots(cfrag, dna3::objects::Mesh, alloc);
            auto claimed = impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, std::uint8_t>>(alloc);
            for (std::uint16_t g = 0; g < numMeshes; ++g) {
                const auto nm = reader.getMeshName(g);
                const auto it = byName.find(impl::makeString(nm.data(), nm.size(), alloc));
                const auto placed = it == byName.end() ? placementOf.end() : placementOf.find(it->second);
                if (placed == placementOf.end()) {
                    std::fprintf(stderr,
                                 "dnaDefinitionToDNA3: merge aborted - DNA mesh %u \"%.*s\" has no mesh of that name in the "
                                 "already-imported rig; the pair is not a lossless match\n",
                                 g,
                                 impl::printedLength<256>(nm.size()),
                                 nm.data() != nullptr ? nm.data() : "");
                    return false;
                }
                const std::uint8_t present{1};
                if (!claimed.emplace(it->second, present).second) {
                    std::fprintf(stderr,
                                 "dnaDefinitionToDNA3: merge aborted - DNA mesh %u \"%.*s\" names a stored mesh another DNA "
                                 "mesh already pairs with; the pair is not a lossless match\n",
                                 g,
                                 impl::printedLength<256>(nm.size()),
                                 nm.data() != nullptr ? nm.data() : "");
                    return false;
                }
                const std::uint32_t L = placed->second.unit;
                const auto slot = static_cast<std::uint32_t>(placed->second.slot);
                const MeshNumVertices vertices = numVerticesOf(reader, g);
                const MeshTopology stored = storedMeshTopology(cfrag, L, slot, &unnumberedChannels);
                const MeshTopology incoming = dnaMeshTopology(MeshTopology{vertices.numVertices,
                                                                           reader.getVertexTextureCoordinateCount(g),
                                                                           reader.getFaceCount(g),
                                                                           reader.getMaximumInfluencePerVertex(g),
                                                                           numBlendShapeChannelsPerMesh[g]},
                                                              vertices.source,
                                                              stored);
                const auto meshes = cfrag.meshes(L);
                if (!pairedMeshAgrees("dnaDefinitionToDNA3",
                                      slot < meshes.names().length() ? meshes.names()[slot] : n2io::Buffer<const char>{},
                                      stored,
                                      incoming,
                                      std::max(widestInfluenceSpanOf(reader, g, vertices.numVertices),
                                               widestInfluenceSpanOf(cfrag, it->second)),
                                      storedMeshListing(cfrag, L, numLODs, it->second, alloc),
                                      listedLods[g])) {
                    return false;
                }
                if (!recordListing(fragment, Format::DNA, dna3::units::meshIdTable, L, numLODs, it->second, listedLods[g])) {
                    return passRefused("dnaDefinitionToDNA3", "recording DNA's LOD listing of a mesh as its LOD set");
                }
                dnaMeshPids[g] = it->second;
            }
            if (numMeshes != 0u && !everyStoredMeshClaimed("dnaDefinitionToDNA3", cfrag, Format::DNA, claimed, alloc)) {
                return false;
            }
        } else {
            if (!meshChunks.everyLODHasOwnChunk()) {
                return passRefused("dnaDefinitionToDNA3", "finding each LOD's own chunk for its meshes");
            }
            const bool meshesAuthored = convertPerLodObjectsAppend(
                numLODs,
                numMeshes,
                [&](std::uint16_t lod) { return reader.getMeshIndicesForLOD(lod); },
                [&](std::uint16_t i) { return reader.getMeshName(i); },
                [&](std::uint16_t lod) { return fragment.meshes(meshChunks.ownChunkOf(lod)); },
                dnaMeshPids,
                "meshes",
                report,
                alloc);
            if (!meshesAuthored) {
                return passRefused("dnaDefinitionToDNA3", "authoring the meshes");
            }
        }
        if (recordFormatOrder(fragment, Format::DNA, dna3::objects::Mesh, dnaMeshPids) == n2io::kInvalidSlot) {
            return passRefused("dnaDefinitionToDNA3", "recording DNA's mesh order");
        }
    }

    // MeshBlendShapeChannelMapping: DEFN-layer (mesh, channel) pairs, each in
    // the chunk of the mesh it names, DNA's order of them kept as the DNA
    // objects::DNAMeshBlendShapeChannelMapping entry; independent of
    // BlendShapeTargetsUnit so it survives ML-only rigs and filtered loads.
    {
        // DNA mesh g -> pid: DNA's mesh list is the mapping.
        const auto meshPid = meshOrderOf(cfrag, Format::DNA, alloc);
        const auto channelPid = dnaBlendShapeChannelPids(reader, cfrag, alloc);

        const auto meshChunk = objectChunks(cfrag, dna3::objects::Mesh, alloc);
        const std::uint16_t numMappings = reader.getMeshBlendShapeChannelMappingCount();
        auto rowsOfChunk = impl::makeVec<pma::Vector<dna3::MeshBlendShapeChannelMapping>>(alloc);
        auto recordOrder = impl::makeVec<n2io::PersistentId>(alloc);
        recordOrder.reserve(numMappings);
        n2io::UnitId last = 0u;
        bool chunkOrdered = true;
        unsigned namingNone = 0u;
        for (std::uint16_t i = 0; i < numMappings; ++i) {
            const auto m = reader.getMeshBlendShapeChannelMapping(i);
            // Malformed rigs can reference meshes/channels past the declared
            // counts; the mapping is stored under a null PID without walking
            // OOB, and the export leaves such a mapping out: one Loss entry.
            const auto mp = (m.meshIndex < meshPid.size()) ? meshPid[m.meshIndex] : n2io::PersistentId{};
            const auto cp =
                (m.blendShapeChannelIndex < channelPid.size()) ? channelPid[m.blendShapeChannelIndex] : n2io::PersistentId{};
            namingNone += (mp == n2io::PersistentId{} || cp == n2io::PersistentId{}) ? 1u : 0u;
            const n2io::UnitId chunk = entryChunk(meshChunk, mp);
            chunkOrdered = chunkOrdered && chunk >= last;
            last = chunk;
            if (rowsOfChunk.size() <= chunk) {
                rowsOfChunk.resize(static_cast<std::size_t>(chunk) + 1u);
            }
            rowsOfChunk[chunk].push_back(dna3::MeshBlendShapeChannelMapping{mp, cp});
            recordOrder.push_back(mp);
        }
        if (namingNone != 0u) {
            char note[224];
            std::snprintf(note,
                          sizeof(note),
                          "meshBlendShapeChannelMappings: %u of %u mapping(s) name a mesh or a blend shape channel the rig "
                          "does not hold; stored naming none, and the export leaves them out",
                          namingNone,
                          static_cast<unsigned>(numMappings));
            addNote(report, Report::Code::MeshBlendShapeChannelMappingsNameNoObject, note);
        }
        if (!chunkOrdered && recordFormatOrder(fragment, Format::DNA, objects::DNAMeshBlendShapeChannelMapping, recordOrder) ==
                                 n2io::kInvalidSlot) {
            return passRefused("dnaDefinitionToDNA3", "recording DNA's order of the mesh blend-shape channel mappings");
        }
        // A stored mapping naming a mesh or channel of `unnumbered` is no row
        // of the file: it keeps its place among the chunk's rows, DNA's
        // taking the others in turn.
        const n2io::ObjectType mapped[] = {dna3::objects::Mesh, dna3::objects::BlendShapeChannel};
        const auto unnumbered = unnumberedObjects(cfrag, Format::DNA, mapped, alloc);
        auto merged = impl::makeVec<dna3::MeshBlendShapeChannelMapping>(alloc);
        for (std::size_t chunk = 0; chunk < rowsOfChunk.size(); ++chunk) {
            const auto& incoming = rowsOfChunk[chunk];
            if (incoming.empty()) {
                continue;
            }
            const auto held = cfrag.meshBlendShapeChannelMappings(static_cast<std::uint32_t>(chunk)).mappings();
            merged.clear();
            std::size_t next = 0;
            for (n2io::LengthType r = 0; r < held.length(); ++r) {
                if (unnumbered.count(held[r].meshId) != 0u || unnumbered.count(held[r].blendShapeChannelId) != 0u) {
                    merged.push_back(held[r]);
                } else if (next < incoming.size()) {
                    merged.push_back(incoming[next++]);
                }
            }
            merged.insert(merged.end(), incoming.begin() + static_cast<std::ptrdiff_t>(next), incoming.end());
            auto rows = fragment.meshBlendShapeChannelMappings(static_cast<std::uint32_t>(chunk)).mappings();
            if (!rows.resize(static_cast<n2io::LengthType>(merged.size()))) {
                return passRefused("dnaDefinitionToDNA3", "shaping the mesh blend-shape channel mappings");
            }
            for (std::size_t r = 0; r < merged.size(); ++r) {
                rows[static_cast<n2io::LengthType>(r)] = merged[r];
            }
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

// DNA-export mesh namespace + per-LOD index lists over DNA's mesh list,
// each mesh at its slot and listed at the LODs the rig lists it at, whichever
// format recorded them: a slot naming no mesh of the LOD axis - a null one -
// is a mesh of no name listed nowhere, as dna3GeometryToDNA numbers it.
ReconstructedNamespace<int> reconstructDNAMeshNamespace(const dna3::Fragment& fragment,
                                                        std::uint16_t numLODs,
                                                        const pma::PolyAllocator<char>& alloc) {
    auto infoOf = impl::makeHashed<impl::PidIndexMap>(alloc);
    auto meshNames = impl::makeVec<impl::String>(alloc);
    auto meshChunksHeld = impl::makeVec<std::uint32_t>(alloc);
    const ChunkLODs meshChunks{fragment, dna3::units::meshIdTable, alloc};
    for (std::uint32_t L = 0; L <= numLODs; ++L) {
        const auto meshes = fragment.meshes(meshChunks.ownChunkOf(L));
        const auto ids = meshes.ids();
        const auto names = meshes.names();
        const std::uint32_t n = static_cast<std::uint32_t>(std::min(ids.length(), names.length()));
        for (std::uint32_t i = 0; i < n; ++i) {
            const auto nm = names[i];
            const std::uint32_t index = static_cast<std::uint32_t>(meshNames.size());
            infoOf.emplace(ids[i], index);
            N2IO_IGNORE_USELESS_CAST_PUSH
            meshNames.push_back(impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc));
            N2IO_IGNORE_USELESS_CAST_POP
            meshChunksHeld.push_back(meshChunks.ownChunkOf(L));
        }
    }
    const auto order = meshOrderOf(fragment, Format::DNA, alloc);
    ReconstructedNamespace<int> out{alloc};
    out.perLodIndices.resize(numLODs);
    out.globalNames.assign(order.size(), impl::makeString("", 0u, alloc));
    for (std::size_t k = 0; k < order.size(); ++k) {
        const auto it = infoOf.find(order[k]);
        if (it == infoOf.end()) {
            continue;
        }
        out.globalNames[k] = meshNames[it->second];
        const auto listing = storedMeshListing(fragment, meshChunksHeld[it->second], numLODs, order[k], alloc);
        for (const n2io::UnitId L : listing) {
            if (L < numLODs) {
                out.perLodIndices[L].push_back(static_cast<std::uint16_t>(k));
            }
        }
    }
    return out;
}

bool dna3DefinitionToDNA(const dna3::Fragment& fragment,
                         dna::DefinitionWriter& writer,
                         std::uint16_t finestLOD,
                         Report& report,
                         const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numLODs = resolveNumLODs(fragment);

    // GUI + raw controls are global in DNA; gather names in ordinal
    // (== DNA index) order. Controls the formats name differently keep the
    // canonical spelling in the table; DNA's own spelling lives in the DNA
    // format names (import-as-merge).
    const auto dnaFormatNames = readFormatNames(fragment, Format::DNA, alloc);
    {
        const auto formatName = [&](const n2io::PersistentId& pid, const impl::String& canonical) -> const impl::String& {
            const auto it = dnaFormatNames.find(pid);
            return (it != dnaFormatNames.end()) ? it->second : canonical;
        };
        const auto guiPids = guiControlOrderOf(fragment, Format::DNA, alloc);
        const auto guiNames = namesInOrder([&](std::uint32_t chunk) { return fragment.guiControls(chunk); },
                                           ChunkLODs{fragment, dna3::units::guiControlIdTable, alloc},
                                           guiPids,
                                           alloc);
        if (!indexListSpanGate(guiNames.size(), "exportDNAStream: DNA's GUI control order")) {
            return false;
        }
        for (std::size_t i = guiNames.size(); i-- > 0;) {
            writer.setGUIControlName(static_cast<std::uint16_t>(i), formatName(guiPids[i], guiNames[i]).c_str());
        }
        const auto rawPids = rawControlOrderOf(fragment, Format::DNA, alloc);
        const auto rawNames = namesInOrder([&](std::uint32_t chunk) { return fragment.rawControls(chunk); },
                                           ChunkLODs{fragment, dna3::units::rawControlIdTable, alloc},
                                           rawPids,
                                           alloc);
        for (std::size_t i = rawNames.size(); i-- > 0;) {
            writer.setRawControlName(static_cast<std::uint16_t>(i), formatName(rawPids[i], rawNames[i]).c_str());
        }
    }

    // Reconstruct flat-global namespace + per-LOD index lists; also build
    // (LOD, slot) -> globalIdx to resolve parent PIDs for setJointHierarchy.
    auto jointNs = reconstructPerLodNamespace(
        fragment,
        [&](std::uint32_t L) { return fragment.joints(L); },
        dna3::units::jointIdTable,
        numLODs,
        alloc);
    // DNA joint index = DNA's joint list. jointNs is ordinal-rank keyed, so
    // it gets remapped through ordinalRank -> dnaRank.
    const auto dnaJointOrder = jointOrderOf(fragment, Format::DNA, alloc);
    const auto ordinalJointOrder = numberedPids(fragment, Format::DNA, dna3::objects::Joint, alloc);
    const auto jointFmtIdx = pidToFormatIdx(dnaJointOrder, alloc);
    pma::Vector<std::uint16_t> ordinalToDna(ordinalJointOrder.size(), std::uint16_t{}, alloc);
    for (std::size_t i = 0; i < ordinalJointOrder.size(); ++i) {
        const auto it = jointFmtIdx.find(ordinalJointOrder[i]);
        ordinalToDna[i] = (it != jointFmtIdx.end()) ? it->second : static_cast<std::uint16_t>(i);
    }
    // Joints the two source formats name differently keep the canonical
    // (first importer's) spelling in the table; DNA's own spelling lives in
    // DNA's format names (import-as-merge).
    const auto jointFormatNames = readFormatNames(fragment, Format::DNA, alloc);
    // Every slot of DNA's joint list is a joint - a null one a root of no
    // name, zero neutrals and no rows, as a null slot of the mesh list is a
    // mesh - for the names, the hierarchy, the neutrals, the joint rows and
    // the joint metadata alike.
    const std::size_t numJoints = dnaJointOrder.size();
    if (!indexListSpanGate(numJoints, "exportDNAStream: DNA's joint order")) {
        return false;
    }
    if (numJoints != 0u) {
        writer.setJointName(static_cast<std::uint16_t>(numJoints - 1u), "");
    }
    for (std::size_t i = jointNs.globalNames.size(); i-- > 0;) {
        const auto fmt = (i < ordinalToDna.size()) ? ordinalToDna[i] : static_cast<std::uint16_t>(i);
        const impl::String* nm = &jointNs.globalNames[i];
        if (i < ordinalJointOrder.size()) {
            const auto ov = jointFormatNames.find(ordinalJointOrder[i]);
            if (ov != jointFormatNames.end()) {
                nm = &ov->second;
            }
        }
        writer.setJointName(fmt, nm->c_str());
    }
    // Per-joint active-LOD sets index the ordinal-sorted flat order,
    // remapped to DNA ranks below.
    auto jointPerLod = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);
    jointPerLod.assign(jointNs.perLodIndices.begin(), jointNs.perLodIndices.end());
    // A second-format import may have recorded deviating joint LOD sets.
    applyFormatLODSets(jointPerLod, ordinalJointOrder, readFormatLODSets(fragment, Format::DNA, alloc));
    if (!remapOrdinalToFormatRank(jointPerLod, ordinalJointOrder, dnaJointOrder)) {
        std::fprintf(stderr, "exportDNAStream: the joint LOD lists cannot be ranked in DNA's joint order\n");
        return false;
    }
    emitLODIndicesWithDedup(
        jointPerLod,
        finestLOD,
        [&](std::uint16_t idx, const std::uint16_t* data, std::uint16_t numIndices) {
            writer.setJointIndices(idx, data, numIndices);
        },
        [&](std::uint16_t lod, std::uint16_t idx) { writer.setLODJointMapping(lod, idx); });

    // Joint hierarchy: walk the same ordinal sort to build (chunk, slot) ->
    // globalIdx, then resolve each parent PID via a PID -> globalIdx map.
    pma::Vector<std::uint16_t> hierarchy(numJoints, 0u, alloc);
    for (std::size_t i = 0; i < numJoints; ++i) {
        hierarchy[i] = static_cast<std::uint16_t>(i);
    }
    const ChunkLODs jointChunks{fragment, dna3::units::jointIdTable, alloc};
    {
        struct Entry {
            n2io::PersistentId pid;
            n2io::UnitId chunk;
            std::uint32_t slot;
        };
        auto entries = impl::makeVec<Entry>(alloc);
        jointChunks.visitChunks([&](n2io::UnitId chunk) {
            if (!jointChunks.isOwnerChunk(chunk)) {
                return true;
            }
            const auto ids = fragment.joints(chunk).ids();
            for (std::uint32_t s = 0; s < ids.length(); ++s) {
                entries.push_back({ids[s], chunk, s});
            }
            return true;
        });
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
            return a.pid.ordinal() < b.pid.ordinal();
        });
        const auto heldJoints = objectChunks(fragment, dna3::objects::Joint, alloc);
        auto globalOf = [&](const n2io::PersistentId& pid, std::uint16_t fallbackIdx) -> std::uint16_t {
            const auto it = jointFmtIdx.find(pid);
            return (it != jointFmtIdx.end()) ? it->second : fallbackIdx;
        };
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const auto& e = entries[i];
            const auto self = globalOf(e.pid, static_cast<std::uint16_t>(i));
            const auto parents = fragment.joints(e.chunk).parentIds();
            const auto parentPid = entryAt(parents, e.slot, n2io::PersistentId{});
            if (self >= hierarchy.size()) {
                continue;
            }
            if (parentPid == e.pid) {
                hierarchy[self] = self;  // self-edge = root
                continue;
            }
            // DNA's hierarchy states a parent for every joint and no "none"
            // but a root's own index: a parent the rig holds where DNA's list
            // numbers no joint has no spelling.
            if (jointFmtIdx.find(parentPid) == jointFmtIdx.end() && heldJoints.find(parentPid) != heldJoints.end()) {
                std::fprintf(stderr,
                             "exportDNAStream: DNA joint %u's parent (ordinal %u) is a joint DNA's joint list does not "
                             "number; DNA requires every parent in that list; the export refuses\n",
                             static_cast<unsigned>(self),
                             parentPid.ordinal());
                return false;
            }
            hierarchy[self] = globalOf(parentPid, self);
        }
    }
    writer.setJointHierarchy(hierarchy.data(), static_cast<std::uint16_t>(hierarchy.size()));

    // Neutral T / R (DNA accepts arrays of Vector3): the owner chunks, sorted
    // by PID ordinal to match `jointNs.globalNames` order.
    pma::Vector<dna::Vector3> neutralT(numJoints, dna::Vector3{0.0f, 0.0f, 0.0f}, alloc);
    pma::Vector<dna::Vector3> neutralR(numJoints, dna::Vector3{0.0f, 0.0f, 0.0f}, alloc);
    {
        struct NEntry {
            std::uint32_t ordinal;
            dna::Vector3 t;
            dna::Vector3 r;
        };
        auto entries = impl::makeVec<NEntry>(alloc);
        entries.reserve(jointNs.globalNames.size());
        // Every component is read by its tag (an unauthored column is the
        // canonical order); legacy DNA stores Euler rotations, so a
        // quaternion record converts under the rig's conventions - the
        // neutral is composed whole, q and -q one rotation, so the plain
        // decode.
        const auto conventions = rotationConventionsOf(fragment);
        jointChunks.visitChunks([&](n2io::UnitId chunk) {
            if (!jointChunks.isOwnerChunk(chunk)) {
                return true;
            }
            const auto joints = fragment.joints(chunk);
            const auto ids = joints.ids();
            const auto positions = joints.neutralTranslations();
            const auto rotations = joints.neutralRotations();
            const auto translationTags = joints.neutralTranslationAttributes();
            const auto rotationTagsColumn = joints.neutralRotationAttributes();
            for (std::uint32_t i = 0; i < ids.length(); ++i) {
                const auto tTags = entryAt(translationTags, i, dna3::JointAttribute3{});
                const auto rTags = entryAt(rotationTagsColumn, i, dna3::JointAttribute4{});
                const auto translation =
                    vectorOfTaggedRecord(entryAt(positions, i, tdm::fvec3{}), tTags, dna3::JointAttribute::TranslationX);
                const tdm::fvec4 rotation = entryAt(rotations, i, tdm::fvec4{});
                const auto euler = quaternionRotationTags(rTags)
                                       ? eulerOfQuaternion(quaternionOfTaggedRecord(rotation, rTags), conventions)
                                       : eulerOfTaggedRecord(rotation, rTags);
                entries.push_back(
                    {ids[i].ordinal(), {translation[0], translation[1], translation[2]}, {euler[0], euler[1], euler[2]}});
            }
            return true;
        });
        std::sort(entries.begin(), entries.end(), [](const NEntry& a, const NEntry& b) { return a.ordinal < b.ordinal; });
        for (std::size_t i = 0; i < entries.size() && i < neutralT.size(); ++i) {
            const auto fmt = (i < ordinalToDna.size()) ? ordinalToDna[i] : static_cast<std::uint16_t>(i);
            if (fmt < neutralT.size()) {
                neutralT[fmt] = entries[i].t;
                neutralR[fmt] = entries[i].r;
            }
        }
    }
    writer.setNeutralJointTranslations(neutralT.data(), static_cast<std::uint16_t>(neutralT.size()));
    writer.setNeutralJointRotations(neutralR.data(), static_cast<std::uint16_t>(neutralR.size()));

    {
        auto ns = reconstructPerLodNamespace(
            fragment,
            [&](std::uint32_t L) { return fragment.blendShapeChannels(L); },
            dna3::units::blendShapeChannelIdTable,
            numLODs,
            alloc);
        // The legacy name table runs through the last named channel, so a
        // rig naming none of its listed channels keeps a table of none. The
        // fragment cannot tell an unnamed channel from one named "": a table
        // the input ended with "" entries exports shorter by that tail.
        if (!indexListSpanGate(ns.globalNames.size(), "exportDNAStream: DNA's blend-shape channel order")) {
            return false;
        }
        std::size_t named = ns.globalNames.size();
        while (named > 0 && ns.globalNames[named - 1u].empty()) {
            --named;
        }
        for (std::size_t i = named; i-- > 0;) {
            writer.setBlendShapeChannelName(static_cast<std::uint16_t>(i), ns.globalNames[i].c_str());
        }
        applyFormatLODSets(ns.perLodIndices,
                           numberedPids(fragment, Format::DNA, dna3::objects::BlendShapeChannel, alloc),
                           readFormatLODSets(fragment, Format::DNA, alloc));
        const auto& perLod = ns.perLodIndices;
        emitLODIndicesWithDedup(
            perLod,
            finestLOD,
            [&](std::uint16_t idx, const std::uint16_t* data, std::uint16_t numIndices) {
                writer.setBlendShapeChannelIndices(idx, data, numIndices);
            },
            [&](std::uint16_t lod, std::uint16_t idx) { writer.setLODBlendShapeChannelMapping(lod, idx); });
    }
    // Membership + numbering come from DNA's list: a channel only the RDF
    // activates is invisible to the DNA export.
    {
        auto ns = reconstructPerLodNamespace(
            fragment,
            [&](std::uint32_t L) { return fragment.animatedMaps(L); },
            dna3::units::animatedMapIdTable,
            numLODs,
            alloc);
        const auto ordinalOrder = numberedPids(fragment, Format::DNA, dna3::objects::AnimatedMap, alloc);
        const auto mapOrder = animatedMapOrderOf(fragment, Format::DNA, alloc);
        const auto memberIdx = pidToFormatIdx(mapOrder, alloc);
        const auto ordRank = pidToFormatIdx(ordinalOrder, alloc);
        // The names and LOD lists are read through 16-bit ranks over the
        // whole namespace, members or not.
        if (!indexListSpanGate(mapOrder.size(), "exportDNAStream: DNA's animated map order") ||
            !indexListSpanGate(ns.globalNames.size(), "exportDNAStream: DNA's animated map namespace")) {
            return false;
        }
        for (std::size_t k = mapOrder.size(); k-- > 0;) {
            const auto it = ordRank.find(mapOrder[k]);
            const bool known = it != ordRank.end() && it->second < ns.globalNames.size();
            writer.setAnimatedMapName(static_cast<std::uint16_t>(k), known ? ns.globalNames[it->second].c_str() : "");
        }
        auto perLod = ns.perLodIndices;
        // A second-format import may have recorded deviating map LOD sets.
        applyFormatLODSets(perLod, ordinalOrder, readFormatLODSets(fragment, Format::DNA, alloc));
        // ordinal ranks -> DNA ranks, dropping rows outside the membership.
        auto memberPerLod = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);
        memberPerLod.resize(perLod.size());
        for (std::size_t L = 0; L < perLod.size(); ++L) {
            memberPerLod[L].reserve(perLod[L].size());
            for (std::size_t i = 0; i < perLod[L].size(); ++i) {
                const auto r = perLod[L][i];
                if (r >= ordinalOrder.size()) {
                    continue;
                }
                const auto mIt = memberIdx.find(ordinalOrder[r]);
                if (mIt != memberIdx.end()) {
                    memberPerLod[L].push_back(mIt->second);
                }
            }
            std::sort(memberPerLod[L].begin(), memberPerLod[L].end());
        }
        emitLODIndicesWithDedup(
            memberPerLod,
            finestLOD,
            [&](std::uint16_t idx, const std::uint16_t* data, std::uint16_t numIndices) {
                writer.setAnimatedMapIndices(idx, data, numIndices);
            },
            [&](std::uint16_t lod, std::uint16_t idx) { writer.setLODAnimatedMapMapping(lod, idx); });
    }
    {
        auto ns = reconstructDNAMeshNamespace(fragment, numLODs, alloc);
        if (!indexListSpanGate(ns.globalNames.size(), "exportDNAStream: DNA's mesh order")) {
            return false;
        }
        for (std::size_t i = ns.globalNames.size(); i-- > 0;) {
            writer.setMeshName(static_cast<std::uint16_t>(i), ns.globalNames[i].c_str());
        }
        emitLODIndicesWithDedup(
            ns.perLodIndices,
            finestLOD,
            [&](std::uint16_t idx, const std::uint16_t* data, std::uint16_t numIndices) {
                writer.setMeshIndices(idx, data, numIndices);
            },
            [&](std::uint16_t lod, std::uint16_t idx) { writer.setLODMeshMapping(lod, idx); });
    }

    // Emit the flat (mesh, channel) pair list; DNA's writer only takes the
    // flat list (reader derives per-LOD indices).
    {
        const auto meshPidToGlobal = buildDNAMeshPidToGlobal(fragment, alloc);
        const ChunkLODs channelChunks{fragment, dna3::units::blendShapeChannelIdTable, alloc};
        const auto channelPidToGlobal = buildPidToGlobalMap(
            numLODs,
            [&](std::uint32_t L) { return fragment.blendShapeChannels(channelChunks.ownerChunkOf(L)); },
            alloc);

        auto stored = impl::makeVec<LODDomainEntry>(alloc);
        const std::uint32_t chunkSpan = chunkSpanOf(fragment);
        for (std::uint32_t chunk = 0; chunk < chunkSpan; ++chunk) {
            const auto rows = fragment.meshBlendShapeChannelMappings(chunk).mappings();
            for (std::uint32_t i = 0; i < rows.length(); ++i) {
                stored.push_back({rows[i].meshId, static_cast<std::uint16_t>(chunk), i});
            }
        }
        const auto ordered =
            inRecordOrder(stored, readFormatOrder(fragment, Format::DNA, objects::DNAMeshBlendShapeChannelMapping, alloc), alloc);
        // A mapping naming a mesh or channel past the units DNA's lists
        // number is named here; one naming no mesh or channel is not.
        const n2io::ObjectType mapped[] = {dna3::objects::Mesh, dna3::objects::BlendShapeChannel};
        const auto unnumberedObjectsMapped = unnumberedObjects(fragment, Format::DNA, mapped, alloc);
        impl::DroppedIndices unnumbered;
        std::uint32_t outIdx = 0;
        for (std::size_t k = 0; k < ordered.size(); ++k) {
            const auto& entry = ordered[k];
            const dna3::MeshBlendShapeChannelMapping row =
                fragment.meshBlendShapeChannelMappings(entry.chunk).mappings()[entry.slot];
            const auto mIt = meshPidToGlobal.find(row.meshId);
            const auto cIt = channelPidToGlobal.find(row.blendShapeChannelId);
            if (mIt == meshPidToGlobal.end() || cIt == channelPidToGlobal.end()) {
                if (unnumberedObjectsMapped.count(row.meshId) != 0u ||
                    unnumberedObjectsMapped.count(row.blendShapeChannelId) != 0u) {
                    unnumbered.add(k);
                }
                continue;
            }
            writer.setMeshBlendShapeChannelMapping(outIdx++, mIt->second, cIt->second);
        }
        impl::reportUnresolvedMembers(report,
                                      "meshBlendShapeChannelMappings",
                                      "entries",
                                      unnumbered,
                                      "",
                                      Report::Code::ReferencesNameNoExportedObject);
    }
    return true;
}

}  // namespace dna3tools
