// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
//
// dna3::Fragment -> legacy-RDF export, a TU of its own: in one object with
// the import it exceeds the COFF section limit under MSVC v140 Debug.

#include <dna3tools/Convert.h>

#include "dna3tools/DNAConversion.h"
#include "dna3tools/DescriptorConventions.h"
#include "dna3tools/DriverActivity.h"
#include "dna3tools/FormatOrder.h"
#include "dna3tools/FormatSchema.h"
#include "dna3tools/GUIToRaw.h"
#include "dna3tools/Loss.h"
#include "dna3tools/MergeGuard.h"
#include "dna3tools/OutputStream.h"
#include "dna3tools/PSDInputs.h"
#include "dna3tools/RDFConversion.h"
#include "dna3tools/Rehome.h"
#include "dna3tools/ReportAccess.h"

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Views.h>
#include <dna3/types/Aliases.h>

#include <arrayview/ArrayView.h>

#include <n2io/Macros.h>
#include <n2io/TypeDefs.h>

#include <pma/MemoryResource.h>
#include <pma/ScopedPtr.h>
#include <pma/TypeDefs.h>

#include <status/Status.h>

#include <trio/streams/MemoryStream.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3tools {

void dna3DescriptorToRDF(const dna3::Fragment& fragment, rdf::DescriptorWriter& writer, const pma::PolyAllocator<char>& alloc) {
    const auto desc = fragment.descriptor();

    {
        const auto dbName = desc.databaseName();
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto s = impl::makeString(dbName.data(), static_cast<std::size_t>(dbName.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        writer.setDBName(s.c_str());
    }

    // Conventions come from the schema Descriptor fields ALONE - they
    // describe the data as stored (the coordinate-system converter rewrites
    // both together), so no overlay may override them.
    writer.setTranslationUnit(translationMeasureToRDF(desc.translationMeasure()));
    writer.setRotationUnit(rotationMeasureToRDF(desc.rotationMeasure()));
    {
        const auto cs = desc.coordinateSystem();
        rdf::CoordinateSystem rdfCs;
        rdfCs.xAxis = axisDirToRDF(cs.x);
        rdfCs.yAxis = axisDirToRDF(cs.y);
        rdfCs.zAxis = axisDirToRDF(cs.z);
        writer.setCoordinateSystem(rdfCs);
    }
    writer.setRotationSequence(rotationSequenceToRDF(desc.rotationSequence()));
    writer.setRotationSign(rotationSignsToRDF(desc.rotationSigns()));
    writer.setFaceWindingOrder(faceWindingToRDF(desc.faceWindingOrder()));

    FormatSource source{0u, 0u, 0u, impl::makeString("", 0u, alloc)};
    if (readFormatSource(fragment, Format::RDF, source)) {
        writer.setDBComplexity(source.databaseComplexity.c_str());
    }
}

bool dna3JointToRDF(const dna3::Fragment& fragment, rdf::JointWriter& writer, const pma::PolyAllocator<char>& alloc) {
    auto slotNames = impl::makeVec<impl::String>(alloc);
    const auto order = formatListOrder(fragment, Format::RDF, dna3::objects::Joint, alloc, &slotNames);
    if (!indexListSpanGate(order.size(), "exportRDFStream: RDF's joint order")) {
        return false;
    }
    const auto slotOf = pidToFormatIdx(order, alloc);
    impl::OrderSlotWalk walk{slotOf, order.size(), alloc};
    // Joints the two source formats name differently keep the first
    // importer's canonical spelling; RDF's own spelling lives in the RDF
    // format names.
    const auto formatNames = readFormatNames(fragment, Format::RDF, alloc);

    writer.clearJoints();
    impl::sizeLegacyTable<std::uint16_t>(order.size(), [&](std::uint16_t last) { writer.setJointName(last, ""); });
    pma::Vector<std::uint16_t> hierarchy(order.size(), 0, alloc);
    // The lowest slot whose joint is a root; order.size() while none is.
    std::size_t root = order.size();
    walk.forEachHeld([&fragment](std::uint32_t L) { return fragment.joints(L); },
                     ChunkLODs{fragment, dna3::units::jointIdTable, alloc},
                     [&](const dna3::Joints<dna3::ReadOnly>& joints, std::uint32_t L) {
                         const auto ids = joints.ids();
                         const auto names = joints.names();
                         const auto parents = joints.parentIds();
                         const auto vm = fragment.jointVisualMetadata(L);
                         const auto colors = vm.colors();
                         const auto radii = vm.radii();
                         return [&writer, &formatNames, &slotOf, &hierarchy, &root, &alloc, ids, names, parents, colors, radii](
                                    std::uint32_t entry,
                                    std::uint16_t slot) {
                             const n2io::PersistentId id = ids[entry];
                             auto s = impl::makeString(alloc);
                             const auto ov = formatNames.find(id);
                             if (ov != formatNames.end()) {
                                 s = ov->second;
                             } else {
                                 const auto nm = entryAt(names, entry, n2io::Buffer<const char>{});
                                 N2IO_IGNORE_USELESS_CAST_PUSH
                                 s.assign(nm.data(), static_cast<std::size_t>(nm.length()));
                                 N2IO_IGNORE_USELESS_CAST_POP
                             }
                             writer.setJointName(slot, s.c_str());

                             // colors: one RGB record per entry; radii: 1 float per entry. Defensive on length.
                             if (entry < colors.length()) {
                                 const auto c = colors[entry];
                                 writer.setJointColor(slot, rdf::Vector3{c[0], c[1], c[2]});
                             }
                             if (entry < radii.length()) {
                                 writer.setJointRadius(slot, radii[entry]);
                             }

                             // Self-edge (parent == self PID) is a root - RDF states a root as its own parent.
                             const auto parentPid = entryAt(parents, entry, n2io::PersistentId{});
                             std::uint16_t parent = slot;
                             if (!(parentPid == id)) {
                                 const auto at = slotOf.find(parentPid);
                                 if (at != slotOf.end()) {
                                     parent = at->second;
                                 }
                             }
                             hierarchy[slot] = parent;
                             if (parent == slot && slot < root) {
                                 root = slot;
                             }
                         };
                     });
    walk.forEachUnheld([&](std::uint16_t gi) {
        const std::size_t g = gi;
        writer.setJointName(gi, g < slotNames.size() ? slotNames[g].c_str() : "");
        hierarchy[g] = root < order.size() ? static_cast<std::uint16_t>(root) : gi;
    });
    if (!hierarchy.empty()) {
        writer.setJointHierarchy(hierarchy.data(), static_cast<std::uint16_t>(hierarchy.size()));
    }
    return true;
}

// Controls the two source formats name differently keep the canonical
// (first importer's) spelling in the table; RDF's own spelling lives in the
// RDF's format names.
void applyControlFormatNames(pma::Vector<ControlRecord>& records,
                             const pma::UnorderedMap<n2io::PersistentId, impl::String>& formatNames) {
    if (formatNames.empty()) {
        return;
    }
    for (std::size_t i = 0; i < records.size(); ++i) {
        const auto it = formatNames.find(records[i].pid);
        if (it != formatNames.end()) {
            records[i].name = it->second;
        }
    }
}

bool dna3ControlToRDF(const dna3::Fragment& fragment,
                      rdf::ControlWriter& writer,
                      Report& report,
                      const pma::PolyAllocator<char>& alloc) {
    auto guiRecords = gatherControlRecords(
        fragment,
        dna3::objects::GUIControl,
        [&](std::uint32_t chunk) { return fragment.guiControls(chunk); },
        ChunkLODs{fragment, dna3::units::guiControlIdTable, alloc},
        [](const dna3::GUIControls<dna3::ReadOnly>& v) {
            const auto mn = v.minValues();
            const auto mx = v.maxValues();
            return [mn, mx](ControlRecord& r, std::uint32_t i) {
                if (i < mn.length())
                    r.minValue = mn[i];
                if (i < mx.length())
                    r.maxValue = mx[i];
            };
        },
        alloc);
    auto rawRecords = gatherControlRecords(
        fragment,
        dna3::objects::RawControl,
        [&](std::uint32_t chunk) { return fragment.rawControls(chunk); },
        ChunkLODs{fragment, dna3::units::rawControlIdTable, alloc},
        [](const dna3::RawControls<dna3::ReadOnly>& v) {
            const auto mn = v.minValues();
            const auto mx = v.maxValues();
            const auto fl = v.flags();
            return [mn, mx, fl](ControlRecord& r, std::uint32_t i) {
                if (i < mn.length())
                    r.minValue = mn[i];
                if (i < mx.length())
                    r.maxValue = mx[i];
                if (i < fl.length())
                    r.flags = fl[i];
            };
        },
        alloc);
    auto psdRecords = gatherControlRecords(
        fragment,
        dna3::objects::PSDControl,
        [&](std::uint32_t chunk) { return fragment.psdControls(chunk); },
        ChunkLODs{fragment, dna3::units::psdControlIdTable, alloc},
        alloc);
    auto mlRecords = gatherControlRecords(
        fragment,
        dna3::objects::MLControl,
        [&](std::uint32_t chunk) { return fragment.mlControls(chunk); },
        ChunkLODs{fragment, dna3::units::mlControlIdTable, alloc},
        alloc);
    auto rbfRecords = gatherControlRecords(
        fragment,
        dna3::objects::RBFControl,
        [&](std::uint32_t chunk) { return fragment.rbfControls(chunk); },
        ChunkLODs{fragment, dna3::units::rbfControlIdTable, alloc},
        alloc);
    // RDF has ONE flat control list where DNA3 splits by flavour, in
    // runtime-buffer order [raw|psd|ml|rbf], and counts it and its GUI
    // controls in 16 bits each.
    const std::size_t numControls = rawRecords.size() + psdRecords.size() + mlRecords.size() + rbfRecords.size();
    if (!indexListSpanGate(guiRecords.size(), "exportRDFStream: RDF's GUI control order") ||
        !indexListSpanGate(numControls,
                           "exportRDFStream: RDF's control list - its raw, PSD, ML and RBF control orders end to end -")) {
        return false;
    }
    for (std::size_t slot = 0; slot < psdRecords.size(); ++slot) {
        if (psdRecords[slot].pid == n2io::PersistentId{}) {
            char note[320];
            std::snprintf(note,
                          sizeof(note),
                          "PSD control slot %u \"%.200s\": no control of the fragment; stated with no net, a file RDF's "
                          "validation refuses",
                          static_cast<unsigned>(slot),
                          psdRecords[slot].name.c_str());
            addNote(report, Report::Code::PSDControlSlotNamesNoControl, note);
        }
    }
    const auto controlFormatNames = readFormatNames(fragment, Format::RDF, alloc);
    applyControlFormatNames(guiRecords, controlFormatNames);
    applyControlFormatNames(rawRecords, controlFormatNames);
    applyControlFormatNames(psdRecords, controlFormatNames);
    applyControlFormatNames(mlRecords, controlFormatNames);
    applyControlFormatNames(rbfRecords, controlFormatNames);

    // GUI has no exported flag.
    writer.clearGUIControls();
    const std::uint16_t numGUIControls = static_cast<std::uint16_t>(guiRecords.size());
    impl::sizeLegacyTable<std::uint16_t>(numGUIControls, [&](std::uint16_t last) { writer.setGUIControlName(last, ""); });
    for (std::uint16_t i = 0; i < numGUIControls; ++i) {
        writer.setGUIControlName(i, guiRecords[i].name.c_str());
        writer.setGUIControlFromValue(i, guiRecords[i].minValue);
        writer.setGUIControlToValue(i, guiRecords[i].maxValue);
    }

    writer.clearControls();
    impl::sizeLegacyTable<std::uint16_t>(numControls, [&](std::uint16_t last) { writer.setControlName(last, ""); });
    std::uint16_t rdfCtlIdx = 0;
    for (const ControlRecord& r : rawRecords) {
        writer.setControlName(rdfCtlIdx, r.name.c_str());
        writer.setControlType(rdfCtlIdx, rdf::ControlType::Raw);
        writer.setControlExportedToRig(rdfCtlIdx, (r.flags & dna3::objectFlags::Exported) != 0u);
        writer.setControlFromValue(rdfCtlIdx, r.minValue);
        writer.setControlToValue(rdfCtlIdx, r.maxValue);
        ++rdfCtlIdx;
    }
    emitFlavour(writer, rdfCtlIdx, psdRecords, rdf::ControlType::PSD);
    emitFlavour(writer, rdfCtlIdx, mlRecords, rdf::ControlType::ML);
    emitFlavour(writer, rdfCtlIdx, rbfRecords, rdf::ControlType::RBF);

    // GUI-to-Raw: the mapping RDF recorded (the first where no importer
    // recorded one), its entries in guiToRawEntriesOf's order.
    impl::setRDFGUIToRawList(writer, impl::exportedGUIToRawListOf(fragment, Format::RDF, report, alloc));
    return true;
}

// RDF-export mesh reverse helpers. A merged fragment interleaves DNA- and RDF-export mesh
// slots; walk only RDF-export slots (skip exclusively DNA-origin) and number by ordinal so
// the flat RDF global order stays dense and consistent across every mesh reference.
pma::Vector<LODDomainEntry> buildRDFMeshDomainOrder(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    const auto placementOf = objectSlots(fragment, dna3::objects::Mesh, alloc);
    const auto order = meshOrderOf(fragment, Format::RDF, alloc);
    auto entries = impl::makeVec<LODDomainEntry>(alloc);
    entries.reserve(order.size());
    for (std::size_t k = 0; k < order.size(); ++k) {
        const auto it = placementOf.find(order[k]);
        if (it != placementOf.end()) {
            entries.push_back(
                {order[k], static_cast<std::uint16_t>(it->second.unit), static_cast<std::uint32_t>(it->second.slot)});
        }
    }
    return entries;
}

// RDF has no null reference: index 0 names an object whenever its kind has
// one. A reference resolving to no exported object is written as 0, a loss
// unless the kind exports nothing and the reference was null - then 0 reads
// back as the same nothing.
static bool lostReference(bool resolved, const n2io::PersistentId& ref, bool kindExported) {
    if (resolved) {
        return false;
    }
    if (kindExported) {
        return true;
    }
    return !(ref == n2io::PersistentId{});
}

impl::PidIndexMap buildRDFMeshPidToGlobal(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    const auto pids = meshOrderOf(fragment, Format::RDF, alloc);
    auto out = impl::makeHashed<impl::PidIndexMap>(alloc);
    out.reserve(pids.size());
    for (std::size_t i = 0; i < pids.size(); ++i) {
        const std::uint32_t index = static_cast<std::uint32_t>(i);
        out.emplace(pids[i], index);
    }
    return out;
}

namespace {

// (pid, chunk, slot) entries below chunkSpanOf over a per-LOD identity table, ordinal-sorted (==
// the authoring format's flat order), from every chunk: DNA-sourced fragments store RBF
// poses/solvers once in their owner chunk, RDF-sourced ones in chunk numLODs - 1.
pma::Vector<LODDomainEntry> gatherChunkEntries(const dna3::Fragment& fragment,
                                               n2io::ObjectType type,
                                               const pma::PolyAllocator<char>& alloc) {
    auto refs = impl::makeVec<LODDomainEntry>(alloc);
    const std::uint32_t chunkSpan = chunkSpanOf(fragment);
    forEachDefinedObject(fragment, type, [&](const n2io::PersistentId& id, const dna3algo::ObjectSlot& at) {
        if (at.unit < chunkSpan) {
            refs.push_back({id, static_cast<std::uint16_t>(at.unit), static_cast<std::uint32_t>(at.slot)});
        }
        return true;
    });
    std::sort(refs.begin(), refs.end(), [](const LODDomainEntry& a, const LODDomainEntry& b) {
        return a.pid.ordinal() < b.pid.ordinal();
    });
    return refs;
}

// Re-rank the entries by a recorded format enumeration order (stable;
// unrecorded pids keep their ordinal-sorted relative position at the tail).
inline void reorderChunkEntries(pma::Vector<LODDomainEntry>& refs, const PidVec& order) {
    if (order.empty()) {
        return;
    }
    const auto fmtIdx = pidToFormatIdx(order, pma::PolyAllocator<char>{order.get_allocator()});
    std::stable_sort(refs.begin(), refs.end(), [&](const LODDomainEntry& a, const LODDomainEntry& b) {
        const auto ia = fmtIdx.find(a.pid);
        const auto ib = fmtIdx.find(b.pid);
        const std::uint32_t ra = (ia != fmtIdx.end()) ? ia->second : 0xFFFFu;
        const std::uint32_t rb = (ib != fmtIdx.end()) ? ib->second : 0xFFFFu;
        return ra < rb;
    });
}

// The RBF poses the RDF export writes, in RDF's order, each at its
// position.
pma::Vector<LODDomainEntry> rbfPoseRefsOf(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    auto refs = gatherChunkEntries(fragment, dna3::objects::RBFPose, alloc);
    reorderChunkEntries(refs, rbfPoseOrderOf(fragment, Format::RDF, alloc));
    return refs;
}

// A net psdNetRefsOf leaves out: its index in the format's net order, its
// PSD control and its inputs, every one dropped.
struct LeftOutNet {
    std::size_t index;
    n2io::PersistentId control;
    const impl::DroppedIndices* inputs;
};

// The entries of `net`: its inputs, keyed by its PSD control's index in
// the format's list (`psdIndexOf`), by the net's index for a control the
// list does not hold; and a control the list holds, which stays in it.
void reportNetLeftOut(Report& report,
                      const pma::UnorderedMap<n2io::PersistentId, std::uint16_t>& psdIndexOf,
                      const LeftOutNet& net) {
    const auto psdIndex = psdIndexOf.find(net.control);
    const bool listed = psdIndex != psdIndexOf.end();
    impl::reportUnresolvedMembers(report,
                                  listed ? "psdControl" : "psdNet",
                                  listed ? std::size_t{psdIndex->second} : net.index,
                                  "input controls",
                                  *net.inputs,
                                  " with their multipliers",
                                  Report::Code::ReferencesNameNoExportedObject);
    if (!listed) {
        return;
    }
    char note[192];
    std::snprintf(note,
                  sizeof(note),
                  "psdControl %u, ordinal %u: the control of psdNet %u, which the export leaves out; stated with no net, a "
                  "file RDF's validation refuses",
                  static_cast<unsigned>(psdIndex->second),
                  net.control.ordinal(),
                  static_cast<unsigned>(net.index));
    addNote(report, Report::Code::PSDControlNetLeftOut, note);
}

// The nets `format`'s export writes, in that format's order, each at its
// PSD control's position; a slot naming no control of the fragment is
// skipped and the nets after it numbered without it, and so is a net every
// input of which names an object the export does not number, as the DNA
// export writes no triplet of it, its entries into `report` where not null.
pma::Vector<LODDomainEntry> psdNetRefsOf(const dna3::Fragment& fragment,
                                         Format format,
                                         Report* report,
                                         const pma::PolyAllocator<char>& alloc) {
    const auto order = psdNetOrderOf(fragment, format, alloc);
    const auto slots = objectSlots(fragment, dna3::objects::PSDControl, alloc);
    const auto unnumbered = unnumberedObjects(fragment, format, kBufferControlTypes, alloc);
    const auto psdIndexOf = pidToFormatIdx(psdControlOrderOf(fragment, format, alloc), alloc);
    auto refs = impl::makeVec<LODDomainEntry>(alloc);
    refs.reserve(order.size());
    for (std::size_t i = 0; i < order.size(); ++i) {
        const auto at = slots.find(order[i]);
        if (at == slots.end()) {
            continue;
        }
        const auto inputs = psdInputControlsOf(fragment.psdControls(at->second.unit), at->second.slot);
        impl::DroppedIndices unnumberedInputs;
        for (std::uint32_t k = 0; k < inputs.length(); ++k) {
            if (unnumbered.count(inputs[k]) != 0u) {
                unnumberedInputs.add(k);
            }
        }
        if (inputs.length() != 0u && unnumberedInputs.numIndices == inputs.length()) {
            if (report != nullptr) {
                reportNetLeftOut(*report, psdIndexOf, LeftOutNet{i, order[i], &unnumberedInputs});
            }
            continue;
        }
        refs.push_back({order[i], static_cast<std::uint16_t>(at->second.unit), static_cast<std::uint32_t>(at->second.slot)});
    }
    return refs;
}

}  // namespace

pma::Vector<pma::Vector<std::uint16_t>> rdfBlendShapeChannelListingOf(const dna3::Fragment& fragment,
                                                                      std::uint16_t numLODs,
                                                                      Report& report,
                                                                      const pma::PolyAllocator<char>& alloc) {
    const auto ordinalOrder = ordinalPids(fragment, dna3::objects::BlendShapeChannel, alloc);
    auto perLod = activeRanksPerLod(fragment,
                                    dna3::objects::BlendShapeChannel,
                                    numLODs,
                                    pidToFormatIdx(ordinalOrder, alloc),
                                    "blendShapeChannels",
                                    report,
                                    alloc);
    applyFormatLODSets(perLod, ordinalOrder, readFormatLODSets(fragment, Format::DNA, alloc));
    return perLod;
}

bool dna3LODToRDF(const dna3::Fragment& fragment, rdf::LODWriter& writer, Report& report, const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numLODs = resolveNumLODs(fragment);
    writer.clearLODs();

    // Joints - per-joint active-LOD sets from the placements. Flat indices
    // come out ordinal-ranked; remap to the RDF format ranks.
    {
        const auto ordinalOrder = ordinalPids(fragment, dna3::objects::Joint, alloc);
        const auto rdfOrder = jointOrderOf(fragment, Format::RDF, alloc);
        auto perLod = activeRanksPerLod(fragment,
                                        dna3::objects::Joint,
                                        numLODs,
                                        pidToFormatIdx(ordinalOrder, alloc),
                                        "joints",
                                        report,
                                        alloc);
        // A second-format import may have recorded deviating joint LOD sets.
        applyFormatLODSets(perLod, ordinalOrder, readFormatLODSets(fragment, Format::RDF, alloc));
        if (!remapOrdinalToFormatRank(perLod, ordinalOrder, rdfOrder)) {
            std::fprintf(stderr, "exportRDFStream: the joint LOD lists cannot be ranked in RDF's joint order\n");
            return false;
        }
        for (std::uint16_t L = 0; L < numLODs; ++L) {
            writer.setLODJointIndices(L, perLod[L].data(), static_cast<std::uint16_t>(perLod[L].size()));
        }
    }
    {
        const auto perLod = rdfBlendShapeChannelListingOf(fragment, numLODs, report, alloc);
        for (std::uint16_t L = 0; L < numLODs; ++L) {
            writer.setLODBlendShapeChannelIndices(L, perLod[L].data(), static_cast<std::uint16_t>(perLod[L].size()));
        }
    }
    // Meshes - only the RDF-export meshes, numbered to match dna3MeshToRDF,
    // and PSD nets - numbered as dna3PSDNetToRDF writes them - both under
    // RDF's own listing where it recorded one.
    const auto lodSets = readFormatLODSets(fragment, Format::RDF, alloc);
    {
        const auto entries = buildRDFMeshDomainOrder(fragment, alloc);
        emitPerLod(
            fragment,
            numLODs,
            entries,
            "mesh",
            dna3::units::meshIdTable,
            [&](std::uint16_t L, const std::uint16_t* d, std::uint16_t n) { writer.setLODMeshIndices(L, d, n); },
            &lodSets,
            report);
    }
    {
        const auto refs = psdNetRefsOf(fragment, Format::RDF, nullptr, alloc);
        auto entries = impl::makeVec<LODDomainEntry>(alloc);
        entries.reserve(refs.size());
        for (std::size_t i = 0; i < refs.size(); ++i) {
            entries.push_back({refs[i].pid, refs[i].chunk, refs[i].slot});
        }
        emitPerLod(
            fragment,
            numLODs,
            entries,
            "psd net",
            dna3::units::psdControlIdTable,
            [&](std::uint16_t L, const std::uint16_t* d, std::uint16_t n) { writer.setLODPSDNetIndices(L, d, n); },
            &lodSets,
            report);
    }
    return true;
}

void dna3MeshToRDF(const dna3::Fragment& fragment,
                   rdf::MeshWriter& writer,
                   Report& report,
                   const pma::PolyAllocator<char>& alloc) {
    const auto entries = buildRDFMeshDomainOrder(fragment, alloc);
    reportMeshesOutsideRecordedList(fragment, Format::RDF, formatLabel<Format::RDF>(), report, alloc);

    writer.clearMeshes();
    impl::sizeLegacyTable<std::uint16_t>(entries.size(), [&](std::uint16_t last) { writer.setMeshExportedToRig(last, false); });
    for (std::size_t g = 0; g < entries.size(); ++g) {
        const auto& e = entries[g];
        const auto meshes = fragment.meshes(static_cast<std::uint32_t>(e.chunk));
        const auto names = meshes.names();
        const auto exp = meshes.flags();
        const std::uint16_t gi = static_cast<std::uint16_t>(g);
        if (e.slot < names.length()) {
            const auto nm = names[e.slot];
            N2IO_IGNORE_USELESS_CAST_PUSH
            const auto s = impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
            N2IO_IGNORE_USELESS_CAST_POP
            writer.setMeshName(gi, s.c_str());
        }
        writer.setMeshExportedToRig(gi, e.slot < exp.length() && (exp[e.slot] & dna3::objectFlags::Exported) != 0u);

        const MeshTopology topology = storedMeshTopology(fragment, e.chunk, e.slot);
        writer.setMeshVertexCount(gi, topology.numVertices);
        writer.setMeshUVCount(gi, topology.numUVs);
        writer.setMeshFaceCount(gi, topology.numFaces);
        writer.setMeshMaximumInfluencePerVertex(gi, static_cast<std::uint16_t>(topology.maxInfluencesPerVertex));
        writer.setMeshBlendShapeChannelCount(gi, static_cast<std::uint16_t>(topology.numBlendShapeChannels));
        const auto geom = fragment.meshGeometries(static_cast<std::uint32_t>(e.chunk)).geometries();

        // Face topology (geometry rows parallel id-table slots): map through the welding table
        // when present (DNA-sourced); emit raw layout indices when empty (definition-only RDF import).
        if (e.slot < geom.length()) {
            const auto row = geom[e.slot];
            const auto layouts = row.vertexLayouts();
            const auto faceIndices = row.faceVertexLayoutIndices();
            auto face = impl::makeVec<std::uint32_t>(alloc);
            impl::forEachHeldFace(row, gi, report, [&](std::uint32_t f, std::uint32_t offset, std::uint32_t length) {
                face.clear();
                for (std::uint32_t k = 0; k < length; ++k) {
                    const std::uint32_t li = faceIndices[static_cast<n2io::LengthType>(offset) + k];
                    face.push_back(li < layouts.length() ? layouts[li].positionIndex : li);
                }
                writer.setMeshFaceVertexIndices(gi, f, face.data(), length);
            });
        }
    }
}

namespace {

// A joint reference that resolves to no RDF joint is dropped: one Loss entry per record.
void reportUnresolvedJoints(Report& report, const char* kind, std::uint16_t index, std::uint32_t unresolved) {
    if (unresolved == 0u) {
        return;
    }
    char note[160];
    std::snprintf(note,
                  sizeof(note),
                  "%s %u: %u joint reference(s) resolve to no RDF joint; dropped",
                  kind,
                  static_cast<unsigned>(index),
                  unresolved);
    addNote(report, Report::Code::ReferencesNameNoExportedObject, note);
}

// A record's references to `members` ("joint", "split joint", "split map")
// past kIndexListSpan are dropped and recorded, `site` (" phase 0", "") the
// part of it that lists: the length kept.
std::size_t
capReferences(Report& report, const char* kind, std::uint32_t index, const char* site, const char* members, std::size_t listed) {
    if (listed <= kIndexListSpan) {
        return listed;
    }
    char note[160];
    std::snprintf(note,
                  sizeof(note),
                  "%s %u%s: %u %s reference(s) beyond RDF's count range; dropped",
                  kind,
                  index,
                  site,
                  static_cast<unsigned>(listed - kIndexListSpan),
                  members);
    addNote(report, Report::Code::ReferencesBeyondRDFRange, note);
    return kIndexListSpan;
}

// A reference to `members` ("split joint", "split map") naming none RDF
// holds - none of the fragment's, or one past kIndexListSpan - is dropped: one
// Loss entry per record, `site` (" phase 0", "") the part of it that lists.
void reportUnheldReferences(Report& report,
                            const char* kind,
                            std::uint32_t index,
                            const char* site,
                            const char* members,
                            std::uint32_t unresolved) {
    if (unresolved == 0u) {
        return;
    }
    char note[160];
    std::snprintf(note,
                  sizeof(note),
                  "%s %u%s: %u %s reference(s) name no %s RDF holds; dropped",
                  kind,
                  index,
                  site,
                  unresolved,
                  members,
                  members);
    addNote(report, Report::Code::ReferencesNameNoExportedObject, note);
}

// RDF's record of a `kind` ("rbfSolver") has no place for a fact, `detail`
// saying which and what becomes of it: one Loss entry for the records
// stating it, `stating` their RDF indices; none stating it records nothing.
// Folded, and without the values, where reportTwistSwingDrop records each
// setup with its axis: a rig's solvers state the same facts, every one.
void
reportUnheldFact(Report& report, Report::Code code, const char* kind, const impl::DroppedIndices& stating, const char* detail) {
    if (stating.numIndices == 0u) {
        return;
    }
    char note[192];
    std::snprintf(note, sizeof(note), "%s(s) %zu..%zu (%zu): %s", kind, stating.first, stating.last, stating.numIndices, detail);
    addNote(report, code, note);
}

// Appends `part`'s Joint members - its own entries of the object type, in
// stored order - as RDF global joint indices; returns how many name no RDF
// joint (a null placeholder or a dangling id).
std::uint32_t rdfJointIndicesOf(const dna3::PartMembers<dna3::ReadOnly>& members,
                                const n2io::PersistentId& part,
                                const pma::UnorderedMap<n2io::PersistentId, std::uint16_t>& jointPidToGlobal,
                                pma::Vector<std::uint16_t>& out) {
    const auto partIds = members.partIds();
    const auto objectTypes = members.objectTypes();
    const auto lists = members.memberIds();
    std::uint32_t unresolved = 0;
    for (n2io::LengthType e = 0; e < partIds.length() && e < objectTypes.length() && e < lists.length(); ++e) {
        if (!(partIds[e] == part) || objectTypes[e] != dna3::objects::Joint) {
            continue;
        }
        const auto list = lists[e];
        for (n2io::LengthType k = 0; k < list.length(); ++k) {
            const auto it = jointPidToGlobal.find(list[k]);
            if (it != jointPidToGlobal.end())
                out.push_back(it->second);
            else
                ++unresolved;
        }
    }
    return unresolved;
}

// Emits the parts at `slots` as RDF records 0..n-1 of `kind`: the name
// verbatim and the Joint members as RDF global joint indices, the members
// past RDF's count range dropped and recorded.
template<class SetName, class SetJoints>
void partSlotsToRDF(const dna3::Fragment& fragment,
                    const RDFPartKind& kind,
                    const pma::Vector<n2io::LengthType>& slots,
                    Report& report,
                    SetName&& setName,
                    SetJoints&& setJoints,
                    const pma::PolyAllocator<char>& alloc) {
    const auto parts = fragment.parts();
    const auto ids = parts.ids();
    const auto names = parts.names();
    const auto members = fragment.partMembers();
    const auto jointPidToGlobal = pidToFormatIdx(jointOrderOf(fragment, Format::RDF, alloc), alloc);
    impl::sizeLegacyTable<std::uint16_t>(slots.size(), [&](std::uint16_t last) { setName(last, ""); });
    for (std::size_t g = 0; g < slots.size(); ++g) {
        const n2io::LengthType slot = slots[g];
        const std::uint16_t index = static_cast<std::uint16_t>(g);
        const auto nm = entryAt(names, slot, n2io::Buffer<const char>{});
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto s = impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        setName(index, s.c_str());
        auto indices = impl::makeVec<std::uint16_t>(alloc);
        reportUnresolvedJoints(report, kind.name, index, rdfJointIndicesOf(members, ids[slot], jointPidToGlobal, indices));
        indices.resize(capReferences(report, kind.name, index, "", "joint", indices.size()));
        setJoints(index, indices.data(), static_cast<std::uint16_t>(indices.size()));
    }
}

// PID -> RDF index over the records of `ids` at `slots`; a slot past `ids`
// (the census holds none) maps nothing.
impl::PidIndexMap heldPidToGlobal(n2io::Buffer<const n2io::PersistentId> ids,
                                  const pma::Vector<n2io::LengthType>& slots,
                                  const pma::PolyAllocator<char>& alloc) {
    auto out = impl::makeHashed<impl::PidIndexMap>(alloc);
    out.reserve(slots.size());
    for (std::size_t g = 0; g < slots.size(); ++g) {
        if (slots[g] < ids.length()) {
            const std::uint32_t index = static_cast<std::uint32_t>(g);
            out.emplace(ids[slots[g]], index);
        }
    }
    return out;
}

// The listed slots the export holds, in their listed order.
void keepHeldSlots(pma::Vector<n2io::LengthType>& slots, const pma::Vector<std::uint8_t>& held) {
    std::size_t kept = 0;
    N2IO_IGNORE_USELESS_CAST_PUSH
    for (std::size_t g = 0; g < slots.size(); ++g) {
        if (held[static_cast<std::size_t>(slots[g])] != 0u) {
            slots[kept] = slots[g];
            ++kept;
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    slots.resize(kept);
}

// The records of `kind` past kIndexListSpan are dropped and recorded.
void capHeldSlots(pma::Vector<n2io::LengthType>& slots, const char* kind, Report& report) {
    if (slots.size() <= kIndexListSpan) {
        return;
    }
    char note[160];
    std::snprintf(note,
                  sizeof(note),
                  "%s: %u record(s) beyond RDF's count range; dropped",
                  kind,
                  static_cast<unsigned>(slots.size() - kIndexListSpan));
    addNote(report, Report::Code::RecordsBeyondRDFRange, note);
    slots.resize(kIndexListSpan);
}

}  // namespace

PartExport buildPartExport(const dna3::Fragment& fragment, Report& report, const pma::PolyAllocator<char>& alloc) {
    PartExport out{alloc};
    const auto parts = fragment.parts();
    const auto ids = parts.ids();
    const auto names = parts.names();
    const auto parents = parts.parentIds();
    const auto mirrorIds = parts.mirrorIds();
    const auto sides = parts.sides();
    const auto vocabularyIds = parts.vocabularyIds();
    const n2io::LengthType idsLength = ids.length();

    auto slotOf = impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, std::size_t>>(alloc);
    N2IO_IGNORE_USELESS_CAST_PUSH
    slotOf.reserve(static_cast<std::size_t>(idsLength));
    N2IO_IGNORE_USELESS_CAST_POP
    for (std::size_t s = 0; s < idsLength; ++s) {
        slotOf.emplace(ids[s], s);
    }

    // The kind of every slot from the recorded entries, each kind's listed
    // slots kept in the entry's order.
    pma::Vector<const RDFPartKind*> kindOfSlot(static_cast<std::size_t>(idsLength), nullptr, alloc);
    const RDFPartKind* const kinds[] = {&kRegionKind, &kJointGroupKind};
    for (std::size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); ++k) {
        const auto order = readFormatOrder(fragment, Format::RDF, kinds[k]->kind, alloc);
        auto& listed = kinds[k] == &kRegionKind ? out.regionSlots : out.jointGroupSlots;
        for (std::size_t g = 0; g < order.size(); ++g) {
            const auto it = slotOf.find(order[g]);
            if (it == slotOf.end() || kindOfSlot[it->second] != nullptr) {
                continue;
            }
            kindOfSlot[it->second] = kinds[k];
            N2IO_IGNORE_USELESS_CAST_PUSH
            listed.push_back(static_cast<n2io::LengthType>(it->second));
            N2IO_IGNORE_USELESS_CAST_POP
        }
    }

    // One pass over the member entries and one over the role rows: the
    // parts listing a member of an object type RDF holds on no part of
    // their kind, and the parts tagging member roles, by slot; an entry or
    // row naming no part of this table follows no part out and is recorded
    // on its own.
    pma::Vector<std::uint32_t> listsOtherObjectType(static_cast<std::size_t>(idsLength), 0u, alloc);
    pma::Vector<std::uint32_t> tagsRoles(static_cast<std::size_t>(idsLength), 0u, alloc);
    {
        char note[160];
        const auto members = fragment.partMembers();
        const auto partIds = members.partIds();
        const auto objectTypes = members.objectTypes();
        const auto lists = members.memberIds();
        for (n2io::LengthType e = 0; e < partIds.length() && e < objectTypes.length(); ++e) {
            const auto it = slotOf.find(partIds[e]);
            if (it == slotOf.end()) {
                std::snprintf(note,
                              sizeof(note),
                              "part member entry %u: names no part of this fragment; dropped",
                              static_cast<unsigned>(e));
                addNote(report, Report::Code::PartMemberNamesNoPart, note);
            } else if (objectTypes[e] != dna3::objects::Joint &&
                       (kindOfSlot[it->second] == nullptr || objectTypes[e] != kindOfSlot[it->second]->listed)) {
                const auto list = entryAt(lists, e, n2io::Buffer<const n2io::PersistentId>{});
                for (n2io::LengthType k = 0; k < list.length() && listsOtherObjectType[it->second] == 0u; ++k) {
                    listsOtherObjectType[it->second] = list[k] == n2io::PersistentId{} ? 0u : 1u;
                }
            }
        }
        const auto rolePartIds = fragment.partMemberRoles().partIds();
        for (n2io::LengthType r = 0; r < rolePartIds.length(); ++r) {
            const auto it = slotOf.find(rolePartIds[r]);
            if (it == slotOf.end()) {
                std::snprintf(note,
                              sizeof(note),
                              "part member role %u: names no part of this fragment; dropped",
                              static_cast<unsigned>(r));
                addNote(report, Report::Code::PartMemberNamesNoPart, note);
            } else {
                tagsRoles[it->second] = 1u;
            }
        }
    }

    pma::Vector<std::uint8_t> held(static_cast<std::size_t>(idsLength), std::uint8_t{0}, alloc);
    for (std::size_t s = 0; s < idsLength; ++s) {
        const auto name = entryAt(names, s, n2io::Buffer<const char>{});
        char note[320];
        const RDFPartKind* const kind = kindOfSlot[s];
        if (kind == nullptr) {
            std::snprintf(note,
                          sizeof(note),
                          "part at slot %u \"%.*s\": neither an RDF region nor an RDF joint group on record; dropped",
                          static_cast<unsigned>(s),
                          impl::printedLength<128>(name.length()),
                          name.data() != nullptr ? name.data() : "");
            addNote(report, Report::Code::PartNeitherRegionNorJointGroup, note);
            continue;
        }
        const bool parented = s < parents.length() && !(parents[s] == n2io::PersistentId{});
        const bool mirrored = s < mirrorIds.length() && !(mirrorIds[s] == n2io::PersistentId{});
        const bool sided =
            s < sides.length() && sides[s] != dna3::SymmetrySide::NoSymmetry && sides[s] != dna3::SymmetrySide::Invalid;
        const bool declaresVocabulary = s < vocabularyIds.length() && !(vocabularyIds[s] == n2io::PersistentId{});
        const bool otherObjectType = listsOtherObjectType[s] != 0u;
        const bool roled = tagsRoles[s] != 0u;
        if (!parented && !mirrored && !sided && !declaresVocabulary && !otherObjectType && !roled) {
            held[s] = std::uint8_t{1};
            continue;
        }
        const char* const reasons[] = {parented ? "has a parent" : nullptr,
                                       mirrored ? "mirrors a part" : nullptr,
                                       sided ? "declares a side" : nullptr,
                                       declaresVocabulary ? "declares a vocabulary" : nullptr,
                                       otherObjectType ? "lists members of an object type RDF holds on no part of the kind"
                                                       : nullptr,
                                       roled ? "tags member roles" : nullptr};
        auto why = impl::makeString(alloc);
        for (std::size_t r = 0; r < sizeof(reasons) / sizeof(reasons[0]); ++r) {
            if (reasons[r] == nullptr) {
                continue;
            }
            if (!why.empty()) {
                why += ", ";
            }
            why += reasons[r];
        }
        std::snprintf(note,
                      sizeof(note),
                      "%s part at slot %u \"%.*s\": %s; RDF holds a flat joint list, so it is dropped",
                      kind->name,
                      static_cast<unsigned>(s),
                      impl::printedLength<128>(name.length()),
                      name.data() != nullptr ? name.data() : "",
                      why.c_str());
        addNote(report, Report::Code::PartBeyondFlatJointList, note);
    }
    keepHeldSlots(out.regionSlots, held);
    keepHeldSlots(out.jointGroupSlots, held);
    capHeldSlots(out.regionSlots, kRegionKind.name, report);
    capHeldSlots(out.jointGroupSlots, kJointGroupKind.name, report);

    // A split joint is held with the one held joint group listing it; one
    // no held group lists (its lister a dropped part, no joint group, or
    // none) or more than one lists leaves, as does a slot the id table or
    // a value column holds no cell of.
    {
        const auto jgPidToGlobal = heldPidToGlobal(ids, out.jointGroupSlots, alloc);
        const std::uint32_t kSeveralGroups = std::numeric_limits<std::uint32_t>::max();
        auto groupOf = impl::makeHashed<impl::PidIndexMap>(alloc);
        {
            const auto members = fragment.partMembers();
            const auto partIds = members.partIds();
            const auto objectTypes = members.objectTypes();
            const auto lists = members.memberIds();
            for (n2io::LengthType e = 0; e < partIds.length() && e < objectTypes.length() && e < lists.length(); ++e) {
                const auto group =
                    objectTypes[e] == kJointGroupKind.listed ? jgPidToGlobal.find(partIds[e]) : jgPidToGlobal.end();
                if (group == jgPidToGlobal.end()) {
                    continue;
                }
                const auto list = lists[e];
                for (n2io::LengthType k = 0; k < list.length(); ++k) {
                    const auto placed = groupOf.emplace(list[k], group->second);
                    if (!placed.second && placed.first->second != group->second) {
                        placed.first->second = kSeveralGroups;
                    }
                }
            }
        }
        const auto splitJoints = fragment.splitJoints();
        const auto splitJointIds = splitJoints.ids();
        const n2io::LengthType multipliers = splitJoints.multipliers().length();
        const n2io::LengthType rotations = splitJoints.rotations().length();
        const n2io::LengthType rotationAttributes = splitJoints.rotationAttributes().length();
        const n2io::LengthType valued = std::min({multipliers, rotations, rotationAttributes});
        const n2io::LengthType length = std::max({splitJointIds.length(), multipliers, rotations, rotationAttributes});
        for (n2io::LengthType s = 0; s < length; ++s) {
            char note[160];
            if (s >= splitJointIds.length() || s >= valued) {
                std::snprintf(note,
                              sizeof(note),
                              "split joint at slot %u: %s; dropped",
                              static_cast<unsigned>(s),
                              s >= splitJointIds.length() ? "no id cell" : "a value column holds no cell of it");
                addNote(report, Report::Code::SplitJointNotExpressible, note);
                continue;
            }
            const auto it = groupOf.find(splitJointIds[s]);
            if (it != groupOf.end() && it->second != kSeveralGroups) {
                out.splitJointSlots.push_back(s);
                out.splitJointGroupIndices.push_back(static_cast<std::uint16_t>(it->second));
                continue;
            }
            std::snprintf(note,
                          sizeof(note),
                          "split joint at slot %u: %s; dropped",
                          static_cast<unsigned>(s),
                          it == groupOf.end() ? "no joint group RDF holds lists it" : "more than one joint group lists it");
            addNote(report, Report::Code::SplitJointNotExpressible, note);
        }
        capHeldSlots(out.splitJointSlots, "split joint", report);
        out.splitJointGroupIndices.resize(out.splitJointSlots.size());
    }
    return out;
}

void dna3RegionToRDF(const dna3::Fragment& fragment,
                     rdf::RegionWriter& writer,
                     const PartExport& partExport,
                     Report& report,
                     const pma::PolyAllocator<char>& alloc) {
    const auto& slots = partExport.regionSlots;
    if (slots.empty())
        return;
    writer.clearRegions();
    partSlotsToRDF(
        fragment,
        kRegionKind,
        slots,
        report,
        [&](std::uint16_t g, const char* name) { writer.setRegionName(g, name); },
        [&](std::uint16_t g, const std::uint16_t* indices, std::uint16_t numIndices) {
            writer.setRegionJointIndices(g, indices, numIndices);
        },
        alloc);
}

void dna3SplitJointsToRDF(const dna3::Fragment& fragment, rdf::SplitJointsWriter& writer, const PartExport& partExport) {
    const auto& slots = partExport.splitJointSlots;
    if (slots.empty())
        return;
    const auto splitJoints = fragment.splitJoints();
    const auto multipliers = splitJoints.multipliers();
    const auto rotations = splitJoints.rotations();
    const auto rotationAttributes = splitJoints.rotationAttributes();

    writer.clearSplitJoints();
    const std::size_t numSplitJoints = std::min(slots.size(), partExport.splitJointGroupIndices.size());
    impl::sizeLegacyTable<std::uint16_t>(numSplitJoints,
                                         [&](std::uint16_t last) { writer.setSplitJointsJointGroupIndex(last, 0u); });
    for (std::size_t g = 0; g < numSplitJoints; ++g) {
        const std::uint16_t index = static_cast<std::uint16_t>(g);
        const n2io::LengthType slot = slots[g];
        writer.setSplitJointsJointGroupIndex(index, partExport.splitJointGroupIndices[g]);
        writer.setSplitJointsMultiplier(index, multipliers[slot]);
        const auto euler = eulerOfTaggedRecord(rotations[slot], rotationAttributes[slot]);
        writer.setSplitJointsRotation(index, rdf::Vector3{euler[0], euler[1], euler[2]});
    }
}

void dna3SplitMapToRDF(const dna3::Fragment& fragment,
                       rdf::SplitMapWriter& writer,
                       Report& report,
                       const pma::PolyAllocator<char>& alloc) {
    const auto smid = fragment.splitMaps();
    const auto ids = smid.ids();
    const auto names = smid.names();
    // RDF's split map g is identity slot g; the slots past RDF's count range
    // (kIndexListSpan) export nothing, recorded once, and a reference to one
    // names no split map RDF holds.
    N2IO_IGNORE_USELESS_CAST_PUSH
    std::size_t listed = static_cast<std::size_t>(ids.length());
    N2IO_IGNORE_USELESS_CAST_POP
    if (listed > kIndexListSpan) {
        char note[160];
        std::snprintf(note,
                      sizeof(note),
                      "splitMap: %u record(s) beyond RDF's count range; dropped",
                      static_cast<unsigned>(listed - kIndexListSpan));
        addNote(report, Report::Code::RecordsBeyondRDFRange, note);
        listed = kIndexListSpan;
    }
    const auto numSplitMaps = static_cast<std::uint16_t>(listed);

    const auto meshPidToGlobal = buildRDFMeshPidToGlobal(fragment, alloc);
    const auto smPidToIdx = buildSingletonPidToIdx([&]() { return fragment.splitMaps(); }, alloc);

    if (numSplitMaps != 0u) {
        writer.clearSplitMaps();
    }
    impl::sizeLegacyTable<std::uint16_t>(numSplitMaps, [&](std::uint16_t last) { writer.setSplitMapName(last, ""); });
    for (std::uint16_t g = 0; g < numSplitMaps; ++g) {
        auto s = impl::makeString(alloc);
        if (g < names.length()) {
            const auto nm = names[g];
            N2IO_IGNORE_USELESS_CAST_PUSH
            s.assign(nm.data(), static_cast<std::size_t>(nm.length()));
            N2IO_IGNORE_USELESS_CAST_POP
        }
        writer.setSplitMapName(g, s.c_str());
    }
    // RDF is one-mesh-per-splitMap; if DNA3 has multiple mask entries for
    // one splitMapId, the first in chunk order over a mesh RDF exports is
    // written and the further ones are dropped, recorded once per split map;
    // a mask ahead of it naming a mesh RDF does not export is dropped and
    // recorded by itself, and the masks naming no split map at all are
    // dropped under one entry.
    pma::Vector<std::uint32_t> masksFromFirstWritten(numSplitMaps, 0u, alloc);
    std::uint32_t masksOfNoSplitMap = 0;
    const std::uint32_t chunkSpan = fragment.unitIdSpan();
    for (std::uint32_t chunk = 0; chunk < chunkSpan; ++chunk) {
        const auto entries = fragment.splitMapMasks(chunk).masks();
        for (std::uint32_t i = 0; i < entries.length(); ++i) {
            const auto p = entries[i];
            const auto smIt = smPidToIdx.find(p.splitMapId());
            if (smIt == smPidToIdx.end()) {
                ++masksOfNoSplitMap;
                continue;
            }
            // A mask of a split map past the count range leaves with it.
            if (smIt->second >= numSplitMaps) {
                continue;
            }
            if (masksFromFirstWritten[smIt->second] != 0u) {
                ++masksFromFirstWritten[smIt->second];
                continue;
            }
            const auto smIdx = static_cast<std::uint16_t>(smIt->second);
            const auto meshIt = meshPidToGlobal.find(p.meshId());
            if (lostReference(meshIt != meshPidToGlobal.end(), p.meshId(), !meshPidToGlobal.empty())) {
                const auto nm = entryAt(names, smIdx, n2io::Buffer<const char>{});
                char note[320];
                std::snprintf(note,
                              sizeof(note),
                              "splitMap %u \"%.*s\": chunk %u mask %u names a mesh RDF does not export; the mask is dropped",
                              static_cast<unsigned>(smIdx),
                              impl::printedLength<128>(nm.length()),
                              nm.data() != nullptr ? nm.data() : "",
                              chunk,
                              i);
                addNote(report, Report::Code::SplitMapMaskNamesNoExportedMesh, note);
                continue;
            }
            writer.setSplitMapMeshIndex(smIdx, static_cast<std::uint16_t>(meshIt != meshPidToGlobal.end() ? meshIt->second : 0u));
            const auto w = p.weights();
            auto weights = impl::makeVec<float>(alloc);
            N2IO_IGNORE_USELESS_CAST_PUSH
            weights.reserve(static_cast<std::size_t>(w.length()));
            N2IO_IGNORE_USELESS_CAST_POP
            for (std::uint32_t k = 0; k < w.length(); ++k)
                weights.push_back(w[k]);
            writer.setSplitMapWeights(smIdx, weights.data(), static_cast<std::uint32_t>(weights.size()));
            masksFromFirstWritten[smIt->second] = 1u;
        }
    }
    for (std::uint16_t g = 0; g < numSplitMaps; ++g) {
        if (masksFromFirstWritten[g] < 2u) {
            continue;
        }
        const auto nm = entryAt(names, g, n2io::Buffer<const char>{});
        char note[288];
        std::snprintf(note,
                      sizeof(note),
                      "splitMap %u \"%.*s\": RDF holds one mask per split map, so its %u further mask(s) are dropped",
                      static_cast<unsigned>(g),
                      impl::printedLength<128>(nm.length()),
                      nm.data() != nullptr ? nm.data() : "",
                      masksFromFirstWritten[g] - 1u);
        addNote(report, Report::Code::SplitMapMasksBeyondOne, note);
    }
    if (masksOfNoSplitMap != 0u) {
        char note[96];
        std::snprintf(note, sizeof(note), "splitMapMasks: %u mask(s) name no split map; dropped", masksOfNoSplitMap);
        addNote(report, Report::Code::SplitMapMasksNameNoSplitMap, note);
    }
}

void dna3JointGroupToRDF(const dna3::Fragment& fragment,
                         rdf::JointGroupWriter& writer,
                         const PartExport& partExport,
                         Report& report,
                         const pma::PolyAllocator<char>& alloc) {
    const auto& slots = partExport.jointGroupSlots;
    if (slots.empty())
        return;
    writer.clearJointGroups();
    partSlotsToRDF(
        fragment,
        kJointGroupKind,
        slots,
        report,
        [&](std::uint16_t g, const char* name) { writer.setJointGroupName(g, name); },
        [&](std::uint16_t g, const std::uint16_t* indices, std::uint16_t numIndices) {
            writer.setJointGroupJointIndices(g, indices, numIndices);
        },
        alloc);
}

namespace impl {

// An expression the export writes for a fragment without a graph: one
// phase, driven by `drivingControl`, named after it, typed as the graph
// export types a leaf by its driver, so re-importing the export exports
// the same.
struct SyntheticExpression {
    n2io::PersistentId drivingControl;
    String name;
    rdf::ExpressionType type;
};

}  // namespace impl

namespace {

// Collect control PID -> name across every LOD of one flavour into `ctlNames`,
// found through `ctlNameOf`; the first flavour naming a PID keeps it.
// Template (not generic lambda): view type varies per flavour under C++11.
template<class ViewFn>
void collectControlNames(ViewFn viewFn,
                         const ChunkLODs& chunks,
                         impl::PidIndexMap& ctlNameOf,
                         pma::Vector<impl::String>& ctlNames) {
    chunks.visitChunks([&](n2io::UnitId chunk) {
        const auto v = viewFn(chunk);
        const auto vids = v.ids();
        const auto names = v.names();
        for (std::uint32_t i = 0; i < vids.length(); ++i) {
            if (i < names.length()) {
                const auto nm = names[i];
                N2IO_IGNORE_USELESS_CAST_PUSH
                const std::uint32_t index = static_cast<std::uint32_t>(ctlNames.size());
                if (ctlNameOf.emplace(vids[i], index).second) {
                    ctlNames.push_back(impl::makeString(nm.data(),
                                                        static_cast<std::size_t>(nm.length()),
                                                        pma::PolyAllocator<char>{ctlNames.get_allocator()}));
                }
                N2IO_IGNORE_USELESS_CAST_POP
            }
        }
        return true;
    });
}

// A fragment without a graph has no phase for RDF's (expression, phase)
// references, yet RDF models every RBF-pose output and every PSD net input
// and output as an expression driving a control: one expression per distinct
// control a table holds, in first-occurrence order - pose outputs in pose
// order, then each net's inputs and output in net order. A reference to no
// control (null, or an id no control table holds) gets no expression; its
// consumer records it.
pma::Vector<impl::SyntheticExpression> buildSyntheticExpressions(const dna3::Fragment& fragment,
                                                                 const pma::PolyAllocator<char>& alloc) {
    auto out = impl::makeVec<impl::SyntheticExpression>(alloc);
    const auto poseRefs = rbfPoseRefsOf(fragment, alloc);
    const auto netRefs = psdNetRefsOf(fragment, Format::RDF, nullptr, alloc);
    if (poseRefs.empty() && netRefs.empty())
        return out;

    auto ctlNameOf = impl::makeHashed<impl::PidIndexMap>(alloc);
    auto ctlNames = impl::makeVec<impl::String>(alloc);
    collectControlNames([&](std::uint32_t chunk) { return fragment.rawControls(chunk); },
                        ChunkLODs{fragment, dna3::units::rawControlIdTable, alloc},
                        ctlNameOf,
                        ctlNames);
    collectControlNames([&](std::uint32_t chunk) { return fragment.psdControls(chunk); },
                        ChunkLODs{fragment, dna3::units::psdControlIdTable, alloc},
                        ctlNameOf,
                        ctlNames);
    collectControlNames([&](std::uint32_t chunk) { return fragment.mlControls(chunk); },
                        ChunkLODs{fragment, dna3::units::mlControlIdTable, alloc},
                        ctlNameOf,
                        ctlNames);
    collectControlNames([&](std::uint32_t chunk) { return fragment.rbfControls(chunk); },
                        ChunkLODs{fragment, dna3::units::rbfControlIdTable, alloc},
                        ctlNameOf,
                        ctlNames);

    auto seen = impl::makeHashed<impl::PidIndexMap>(alloc);
    const auto add = [&](const n2io::PersistentId& pid) {
        const auto named = ctlNameOf.find(pid);
        const std::uint32_t unused = 0u;
        if (named == ctlNameOf.end() || !seen.emplace(pid, unused).second)
            return;
        out.push_back(impl::SyntheticExpression{pid, ctlNames[named->second], leafTypeOf(pid.objectType())});
    };
    for (const auto& ref : poseRefs) {
        const auto outs = fragment.rbfPoses(static_cast<std::uint32_t>(ref.chunk)).outputRBFControlIds();
        if (ref.slot >= outs.length())
            continue;
        const auto row = outs[ref.slot];
        for (std::uint32_t k = 0; k < row.length(); ++k) {
            add(row[k]);
        }
    }
    for (const auto& ref : netRefs) {
        const auto inputs = psdInputControlsOf(fragment.psdControls(static_cast<std::uint32_t>(ref.chunk)), ref.slot);
        for (std::uint32_t k = 0; k < inputs.length(); ++k) {
            add(inputs[k]);
        }
        add(ref.pid);
    }
    return out;
}

// Control id -> its index of RDF's flat control list [raw|psd|ml|rbf]: its
// first slot of the four orders end to end. A slot of no control maps
// nothing: the null id names none.
impl::PidIndexMap buildControlPidToFlatIdx(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    auto ctlPidToIdx = impl::makeHashed<impl::PidIndexMap>(alloc);
    std::uint16_t idx = 0;
    auto addFlavour = [&](const PidVec& pids) {
        for (std::size_t i = 0; i < pids.size(); ++i) {
            const std::uint32_t index = idx++;
            if (!(pids[i] == n2io::PersistentId{})) {
                ctlPidToIdx.emplace(pids[i], index);
            }
        }
    };
    addFlavour(rawControlOrderOf(fragment, Format::RDF, alloc));
    addFlavour(psdControlOrderOf(fragment, Format::RDF, alloc));
    addFlavour(mlControlOrderOf(fragment, Format::RDF, alloc));
    addFlavour(rbfControlOrderOf(fragment, Format::RDF, alloc));
    return ctlPidToIdx;
}

}  // namespace

// DNA3 names a phase PID owned through `Expressions::expressionPhaseIds` (RDF phase
// number == list position); the export addresses it as (expression, phase).
// A list entry naming no phase row keeps its position as kNoPhaseSlot
// (exports as an empty phase) so later positions stay stable; a phase
// listed twice keeps its first address.
struct PhaseRef {
    std::uint16_t expression;
    std::uint16_t phase;
};

// The record holding a phase or control reference, named by the Loss entry
// an unresolvable one records: "<owner> <index> <slot>[ <index>[ <leaf>
// <index>]]"; a null leaf is absent. `expressionOnly`: the record carries the
// expression index alone, so a control shared by phases of one expression
// loses nothing there.
constexpr std::uint32_t kSingularSlot = ~0u;
struct RefSite {
    const char* owner;
    std::uint32_t ownerIndex;
    const char* slot;
    std::uint32_t slotIndex;
    const char* leaf;
    std::uint32_t leafIndex;
    bool expressionOnly;
};

struct PhaseExport {
    // Per expression (flat dna3-g index): phase slots in list order.
    pma::Vector<pma::Vector<std::uint32_t>> slotsOfExpression;
    // Per expression: the RDF index of its own record.
    pma::Vector<std::uint16_t> indexOfExpression;
    // Per expression: 1 where its phases are written as phase records past
    // its own record, 0 where its own record alone states them.
    pma::Vector<std::uint8_t> spellsPhases;
    // The RDF expression records the layout takes, past 0xFFFF when RDF's
    // expression index cannot name them all.
    std::uint32_t numRecords;
    // The (expression, phase) addresses the three maps below index.
    pma::Vector<PhaseRef> refs;
    // Phase PID -> (expression, phase).
    impl::PidIndexMap refOfPhase;
    // Driving control PID -> the first (expression, phase) it drives -
    // control-space consumers (PSD net inputs, RBF pose outputs) invert
    // through it. Exact when each control drives one phase; a control shared
    // by several phases resolves to the first, and every control-space use
    // of it is recorded (the expression graph itself keeps each phase's
    // control, so an unused shared control loses nothing).
    impl::PidIndexMap refOfDrivingControl;
    // Shared driving control PID -> another phase it drives, one of another
    // expression when there is one (an expression-only site loses nothing to
    // phases of the first's expression).
    impl::PidIndexMap secondPhaseOfDrivingControl;
    // The expressions written for a fragment without a graph; expression g
    // is synthetic[g], and refOfDrivingControl maps its control to (g, 0).
    pma::Vector<impl::SyntheticExpression> synthetic;
    Report* report;

    PhaseExport(Report& reportIn, const pma::PolyAllocator<char>& alloc) :
        slotsOfExpression{impl::makeVec<pma::Vector<std::uint32_t>>(alloc)},
        indexOfExpression{impl::makeVec<std::uint16_t>(alloc)},
        spellsPhases{impl::makeVec<std::uint8_t>(alloc)},
        numRecords{0u},
        refs{impl::makeVec<PhaseRef>(alloc)},
        refOfPhase{impl::makeHashed<impl::PidIndexMap>(alloc)},
        refOfDrivingControl{impl::makeHashed<impl::PidIndexMap>(alloc)},
        secondPhaseOfDrivingControl{impl::makeHashed<impl::PidIndexMap>(alloc)},
        synthetic{impl::makeVec<impl::SyntheticExpression>(alloc)},
        report{&reportIn} {
    }

    // The RDF expression index a reference to a phase names (a synthetic
    // expression its position): a phase no record carries is named by its
    // expression's own record.
    std::uint16_t indexOf(const PhaseRef& ref) const {
        if (ref.expression >= indexOfExpression.size()) {
            return ref.expression;
        }
        const std::uint16_t record = ref.phase == 0u ? kNoExpression : recordOf(ref.expression, ref.phase);
        return record == kNoExpression ? indexOfExpression[ref.expression] : record;
    }

    // The RDF record carrying phase `p` of expression `g` (a synthetic
    // expression its position): kNoExpression for a later phase its own record
    // alone states.
    std::uint16_t recordOf(std::uint16_t g, std::uint16_t p) const {
        if (g >= indexOfExpression.size()) {
            return g;
        }
        const std::uint16_t main = indexOfExpression[g];
        if (spellsPhases[g] != 0u) {
            return static_cast<std::uint16_t>(main + 1u + p);
        }
        return p == 0u ? main : kNoExpression;
    }

    // Every record past an expression's own one is a phase record, holding
    // one phase function each, in record order: the phase function of phase
    // `p` of multi-phase expression `g`, and the number the layout takes.
    std::uint16_t phaseFunctionOf(std::uint16_t g, std::uint16_t p) const {
        return static_cast<std::uint16_t>(std::uint32_t{recordOf(g, p)} - std::uint32_t{g} - 1u);
    }
    std::uint32_t numPhaseFunctions() const {
        return indexOfExpression.empty() ? 0u : numRecords - static_cast<std::uint32_t>(indexOfExpression.size());
    }

    // An unresolvable reference (a null or dangling phase PID; a control
    // driving no exported phase) is malformed fragment content: recorded,
    // then written as expression 0 - RDF has no null expression reference.
    PhaseRef refOf(const n2io::PersistentId& phasePid, const RefSite& site) const {
        const auto it = refOfPhase.find(phasePid);
        if (it == refOfPhase.end()) {
            record(site,
                   Report::Code::PhaseReferenceUnresolved,
                   "phase reference resolves to no exported phase; written as expression 0");
            return PhaseRef{0u, 0u};
        }
        return refs[it->second];
    }

    // A phase's input by position; a list too short for the position is
    // malformed fragment content, recorded and written as expression 0
    // alike.
    PhaseRef refOfInput(n2io::Buffer<const n2io::PersistentId> inputs, std::uint32_t index, const RefSite& site) const {
        if (index >= inputs.length()) {
            record(site, Report::Code::PhaseReferenceAbsent, "no phase reference; written as expression 0");
            return PhaseRef{0u, 0u};
        }
        return refOf(inputs[index], site);
    }

    PhaseRef refOfControl(const n2io::PersistentId& controlPid, const RefSite& site) const {
        const auto it = refOfDrivingControl.find(controlPid);
        if (it == refOfDrivingControl.end()) {
            record(site, Report::Code::ControlDrivesNoExportedPhase, "control drives no exported phase; written as expression 0");
            return PhaseRef{0u, 0u};
        }
        recordIfShared(controlPid, site);
        return refs[it->second];
    }

    // True when an entry was recorded.
    bool recordIfShared(const n2io::PersistentId& controlPid, const RefSite& site) const {
        const auto second = secondPhaseOfDrivingControl.find(controlPid);
        if (second == secondPhaseOfDrivingControl.end()) {
            return false;
        }
        const auto first = refOfDrivingControl.find(controlPid);
        assert(first != refOfDrivingControl.end() && "recordIfShared: a second phase without a first");
        if (first == refOfDrivingControl.end()) {
            return false;
        }
        const PhaseRef firstRef = refs[first->second];
        const PhaseRef secondRef = refs[second->second];
        if (site.expressionOnly && firstRef.expression == secondRef.expression) {
            return false;
        }
        char detail[128];
        std::snprintf(detail,
                      sizeof(detail),
                      "control drives phases (%u, %u) and (%u, %u); exported as the first",
                      firstRef.expression,
                      firstRef.phase,
                      secondRef.expression,
                      secondRef.phase);
        record(site, Report::Code::ControlDrivesSeveralPhases, detail);
        return true;
    }

    void record(const RefSite& site, Report::Code code, const char* detail) const {
        char where[128];
        if (site.leaf != nullptr) {
            std::snprintf(where,
                          sizeof(where),
                          "%s %u %s %u %s %u",
                          site.owner,
                          site.ownerIndex,
                          site.slot,
                          site.slotIndex,
                          site.leaf,
                          site.leafIndex);
        } else if (site.slotIndex == kSingularSlot) {
            std::snprintf(where, sizeof(where), "%s %u %s", site.owner, site.ownerIndex, site.slot);
        } else {
            std::snprintf(where, sizeof(where), "%s %u %s %u", site.owner, site.ownerIndex, site.slot, site.slotIndex);
        }
        // `where`, the separator and the longest detail a caller formats (192).
        char note[sizeof(where) + 2 + 192];
        std::snprintf(note, sizeof(note), "%s: %s", where, detail);
        addNote(*report, code, note);
    }
};

namespace {

bool namedAs(n2io::Buffer<const char> name, const impl::String& expected) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::size_t length = static_cast<std::size_t>(name.length());
    N2IO_IGNORE_USELESS_CAST_POP
    return length == expected.size() && (length == 0u || std::memcmp(name.data(), expected.data(), length) == 0);
}

// Whether an expression of several phases is what the RDF import makes of a
// record stating a phase count no phase record spells, so that its own
// record alone restates it: phase 0 carries the expression's name, and every
// later phase is named as its record would be, exported and driven by
// nothing, and referenced only as an input of the phase at its own number of
// an expression of several phases - where the import reads it back - the
// last one so, as the import holds no phase nothing reads. A read the export
// restates is one whose reader's phase 0 names the same expression at the
// same input position: RDF's one function row names that expression.
class OwnRecordShape {
public:
    OwnRecordShape(const dna3::Fragment& fragment, const PhaseExport& phaseExport, const pma::PolyAllocator<char>& alloc) :
        fragment_{&fragment},
        alloc_{alloc},
        uses_{impl::makeHashed<impl::PidIndexMap>(alloc)} {
        noteInputs(phaseExport);
        const auto pd = fragment.psdDefinitions();
        for (const auto& column :
             {pd.complexExpressionPhaseIds(), pd.targetExpressionPhaseIds(), pd.correctiveExpressionPhaseIds()}) {
            for (std::uint32_t d = 0; d < column.length(); ++d) {
                note(column[d], kReadOtherwise);
            }
        }
        const auto lists = fragment.partMembers().memberIds();
        for (n2io::LengthType e = 0; e < lists.length(); ++e) {
            const auto list = lists[e];
            for (n2io::LengthType k = 0; k < list.length(); ++k) {
                note(list[k], kReadOtherwise);
            }
        }
    }

    bool holds(std::uint32_t g, const pma::Vector<std::uint32_t>& slots) const {
        const auto names = fragment_->expressions().names();
        const auto phases = fragment_->expressionPhases();
        if (g >= names.length()) {
            return false;
        }
        const auto own = names[g];
        N2IO_IGNORE_USELESS_CAST_PUSH
        auto expected = impl::makeString(own.data(), static_cast<std::size_t>(own.length()), alloc_);
        N2IO_IGNORE_USELESS_CAST_POP
        const std::size_t ownLength = expected.size();
        for (std::size_t p = 0; p < slots.size(); ++p) {
            const std::uint32_t slot = slots[p];
            if (slot >= phases.names().length() || slot >= phases.flags().length() ||
                slot >= phases.drivingControlIds().length() || slot >= phases.ids().length()) {
                return false;
            }
            if (p != 0u) {
                expected.resize(ownLength);
                expected.append(phaseRecordSuffix(static_cast<std::uint16_t>(p)).text);
                if (!unspelled(phases.ids()[slot], p + 1u == slots.size()) ||
                    (phases.flags()[slot] & dna3::objectFlags::Exported) != 0u ||
                    !(phases.drivingControlIds()[slot] == n2io::PersistentId{})) {
                    return false;
                }
            }
            if (!namedAs(phases.names()[slot], expected)) {
                return false;
            }
        }
        return true;
    }

private:
    enum : std::uint32_t {
        kReadAtItsNumber = 1u,
        kReadOtherwise = 2u
    };

    void noteInputs(const PhaseExport& phaseExport) {
        for (const auto& slots : phaseExport.slotsOfExpression) {
            for (std::size_t r = 0; r < slots.size(); ++r) {
                noteInputsOf(phaseExport, slots, r);
            }
        }
    }

    // The inputs of phase `r` of the expression listing `slots`.
    void noteInputsOf(const PhaseExport& phaseExport, const pma::Vector<std::uint32_t>& slots, std::size_t r) {
        const auto inputLists = fragment_->expressionPhases().inputPhaseIds();
        const auto inputs = entryAt(inputLists, slots[r], n2io::Buffer<const n2io::PersistentId>{});
        const auto first = entryAt(inputLists, slots[0], n2io::Buffer<const n2io::PersistentId>{});
        for (std::uint32_t j = 0; j < inputs.length(); ++j) {
            const auto it = phaseExport.refOfPhase.find(inputs[j]);
            if (it == phaseExport.refOfPhase.end()) {
                continue;
            }
            const PhaseRef read = phaseExport.refs[it->second];
            const auto named = j < first.length() ? phaseExport.refOfPhase.find(first[j]) : phaseExport.refOfPhase.end();
            const bool restated = slots.size() > 1u && read.phase == r && named != phaseExport.refOfPhase.end() &&
                                  phaseExport.refs[named->second].expression == read.expression &&
                                  phaseExport.refs[named->second].phase == 0u;
            note(inputs[j], restated ? kReadAtItsNumber : kReadOtherwise);
        }
    }

    // Keeps the use that restates the phase less.
    void note(const n2io::PersistentId& phase, std::uint32_t use) {
        const auto found = uses_.emplace(phase, use);
        if (!found.second && found.first->second < use) {
            found.first->second = use;
        }
    }

    bool unspelled(const n2io::PersistentId& phase, bool last) const {
        const auto it = uses_.find(phase);
        const std::uint32_t use = it == uses_.end() ? 0u : it->second;
        return use != kReadOtherwise && (!last || use == kReadAtItsNumber);
    }

    const dna3::Fragment* fragment_;
    pma::PolyAllocator<char> alloc_;
    impl::PidIndexMap uses_;
};

}  // namespace

PhaseExport buildPhaseExport(const dna3::Fragment& fragment, Report& report, const pma::PolyAllocator<char>& alloc) {
    PhaseExport out{report, alloc};
    const auto numExprs = fragment.expressions().ids().length();
    if (numExprs == 0u) {
        out.synthetic = buildSyntheticExpressions(fragment, alloc);
        for (std::uint16_t g = 0; g < static_cast<std::uint16_t>(out.synthetic.size()); ++g) {
            const std::uint32_t index = static_cast<std::uint32_t>(out.refs.size());
            if (out.refOfDrivingControl.emplace(out.synthetic[g].drivingControl, index).second) {
                out.refs.push_back(PhaseRef{g, 0u});
            }
        }
        out.numRecords = static_cast<std::uint32_t>(out.synthetic.size());
        return out;
    }
    const auto phasePidToSlot = buildSingletonPidToIdx([&]() { return fragment.expressionPhases(); }, alloc);
    const auto lists = fragment.expressions().expressionPhaseIds();
    const auto driving = fragment.expressionPhases().drivingControlIds();

    out.slotsOfExpression.resize(static_cast<std::size_t>(numExprs));
    const auto n = std::min(numExprs, lists.length());
    for (std::uint32_t g = 0; g < n; ++g) {
        const auto list = lists[g];
        auto& slots = out.slotsOfExpression[g];
        N2IO_IGNORE_USELESS_CAST_PUSH
        slots.reserve(static_cast<std::size_t>(list.length()));
        N2IO_IGNORE_USELESS_CAST_POP
        for (std::uint32_t r = 0; r < list.length(); ++r) {
            const auto pid = list[r];
            const auto sit = phasePidToSlot.find(pid);
            if (sit == phasePidToSlot.end()) {
                slots.push_back(kNoPhaseSlot);
                continue;
            }
            const std::uint32_t s = sit->second;
            slots.push_back(s);
            const PhaseRef ref{static_cast<std::uint16_t>(g), static_cast<std::uint16_t>(r)};
            const std::uint32_t index = static_cast<std::uint32_t>(out.refs.size());
            if (!out.refOfPhase.emplace(pid, index).second) {
                continue;
            }
            out.refs.push_back(ref);
            if (s < driving.length() && driving[s] != n2io::PersistentId{}) {
                const std::uint32_t firstIndex = static_cast<std::uint32_t>(out.refs.size());
                const auto first = out.refOfDrivingControl.emplace(driving[s], firstIndex);
                if (first.second) {
                    out.refs.push_back(ref);
                } else {
                    const std::uint32_t secondIndex = static_cast<std::uint32_t>(out.refs.size());
                    const auto second = out.secondPhaseOfDrivingControl.emplace(driving[s], secondIndex);
                    if (second.second) {
                        out.refs.push_back(ref);
                    } else if (out.refs[second.first->second].expression == out.refs[first.first->second].expression &&
                               ref.expression != out.refs[first.first->second].expression) {
                        out.refs[second.first->second] = ref;
                    }
                }
            }
        }
    }
    out.indexOfExpression.resize(static_cast<std::size_t>(numExprs));
    out.spellsPhases.resize(static_cast<std::size_t>(numExprs));
    const OwnRecordShape ownRecord{fragment, out, alloc};
    for (std::uint32_t g = 0; g < numExprs; ++g) {
        out.indexOfExpression[g] = static_cast<std::uint16_t>(out.numRecords);
        const auto listed = out.slotsOfExpression[g].size();
        out.spellsPhases[g] = listed > 1u && !ownRecord.holds(g, out.slotsOfExpression[g]) ? 1u : 0u;
        out.numRecords += out.spellsPhases[g] != 0u ? 1u + static_cast<std::uint32_t>(listed) : 1u;
    }
    return out;
}

namespace {

// RDF's index of the control driving a phase record, kNoControl for one
// RDF's control orders do not list. A driving id naming no control the
// fragment holds - held as the orders judge it, objectChunks - is a
// reference dropped: recorded as an unheld reference where the record is
// not exported to rig, under a code of its own where it is, the file RDF's
// validation refuses. The null id states no control, and a control the
// fragment holds that the orders do not name leaves as none with no entry.
class DrivingControlIndices {
public:
    DrivingControlIndices(const dna3::Fragment& fragment, const PhaseExport& phaseExport, const pma::PolyAllocator<char>& alloc) :
        fragment_{&fragment},
        phaseExport_{&phaseExport},
        alloc_{alloc},
        listed_{buildControlPidToFlatIdx(fragment, alloc)},
        held_{impl::makeVec<HeldType>(alloc)} {
    }

    std::uint16_t indexOf(n2io::PersistentId control, bool exported, std::uint32_t expression, std::uint32_t phase) {
        const auto it = listed_.find(control);
        if (it != listed_.end()) {
            return static_cast<std::uint16_t>(it->second);
        }
        if (!(control == n2io::PersistentId{})) {
            recordUnheld(control, exported, expression, phase);
        }
        return kNoControl;
    }

private:
    struct HeldType {
        n2io::ObjectType type;
        impl::PidIndexMap chunks;
    };

    // Apart from indexOf, which every phase record calls: the listed and
    // the null id pay no more than the lookup.
    void recordUnheld(n2io::PersistentId control, bool exported, std::uint32_t expression, std::uint32_t phase) {
        if (holds(control)) {
            return;
        }
        if (exported) {
            char detail[192];
            std::snprintf(detail,
                          sizeof(detail),
                          "exported to rig, its driving control of ordinal %u names no control the fragment holds; stated "
                          "exported with no control, a file RDF's validation refuses",
                          control.ordinal());
            phaseExport_->record(RefSite{"expression", expression, "phase", phase, nullptr, 0u, false},
                                 Report::Code::ExportedPhaseDriverNamesNoControl,
                                 detail);
        } else {
            char site[24];
            std::snprintf(site, sizeof(site), " phase %u", phase);
            reportUnheldReferences(*phaseExport_->report, "expression", expression, site, "driving control", 1u);
        }
    }

    // The controls of a type are gathered at the first id of it asked.
    bool holds(n2io::PersistentId control) {
        const n2io::ObjectType controlTypes[] = {dna3::objects::RawControl,
                                                 dna3::objects::PSDControl,
                                                 dna3::objects::MLControl,
                                                 dna3::objects::RBFControl};
        const n2io::ObjectType type = control.objectType();
        bool controlType = false;
        for (const n2io::ObjectType held : controlTypes) {
            controlType = controlType || held == type;
        }
        if (!controlType) {
            return false;
        }
        for (const HeldType& held : held_) {
            if (held.type == type) {
                return held.chunks.find(control) != held.chunks.end();
            }
        }
        held_.push_back(HeldType{type, objectChunks(*fragment_, type, alloc_)});
        return held_.back().chunks.find(control) != held_.back().chunks.end();
    }

    const dna3::Fragment* fragment_;
    const PhaseExport* phaseExport_;
    pma::PolyAllocator<char> alloc_;
    impl::PidIndexMap listed_;
    pma::Vector<HeldType> held_;
};

}  // namespace

void dna3ExpressionToRDF(const dna3::Fragment& fragment,
                         rdf::RigDefinitionWriter& writer,
                         const PhaseExport& phaseExport,
                         const PartExport& partExport,
                         Report& report,
                         const pma::PolyAllocator<char>& alloc) {
    const auto xp = fragment.expressions();
    const auto ids = xp.ids();
    const std::uint16_t idsLength = static_cast<std::uint16_t>(ids.length());

    writer.clearExpressions();
    writer.clearSplitExpressionFunctions();
    writer.clearSubtractExpressionFunctions();
    writer.clearSumExpressionFunctions();
    writer.clearPhaseExpressionFunctions();
    impl::sizeLegacyTable<std::uint16_t>(phaseExport.numRecords, [&](std::uint16_t last) { writer.setExpressionName(last, ""); });

    DrivingControlIndices drivingControls{fragment, phaseExport, alloc};

    if (idsLength == 0u) {
        const auto& syn = phaseExport.synthetic;
        for (std::uint16_t g = 0; g < static_cast<std::uint16_t>(syn.size()); ++g) {
            writer.setExpressionName(g, syn[g].name.c_str());
            writer.setExpressionType(g, syn[g].type);
            writer.setExpressionExportedToRig(g, false);
            writer.setExpressionPhaseCount(g, 1u);
            writer.setExpressionControlIndex(g, drivingControls.indexOf(syn[g].drivingControl, false, g, 0u));
            writer.setExpressionFunctionType(g, rdf::ExpressionFunctionType::NoOperation);
            writer.setExpressionFunctionIndex(g, kNoFunction);
        }
        return;
    }

    const auto splitJointsPidToGlobal = heldPidToGlobal(fragment.splitJoints().ids(), partExport.splitJointSlots, alloc);
    const auto splitMapPidToGlobal = buildSingletonPidToIdx([&]() { return fragment.splitMaps(); }, alloc);

    const auto names = xp.names();
    const auto types = xp.types();
    const auto phases = fragment.expressionPhases();
    const auto phaseNames = phases.names();
    const auto flags = phases.flags();
    const auto driving = phases.drivingControlIds();
    const auto functionTypes = phases.functionTypes();
    const auto inputPhaseIds = phases.inputPhaseIds();
    const auto multipliers = phases.multipliers();
    const auto splitJointIds = phases.splitJointIds();
    const auto splitMapIds = phases.splitMapIds();
    const auto inputsOf = [&inputPhaseIds](std::uint32_t slot) {
        return entryAt(inputPhaseIds, slot, n2io::Buffer<const n2io::PersistentId>{});
    };
    const auto multipliersOf = [&multipliers](std::uint32_t slot) {
        return entryAt(multipliers, slot, n2io::Buffer<const float>{});
    };
    const auto splitJointsOf = [&splitJointIds](std::uint32_t slot) {
        return entryAt(splitJointIds, slot, n2io::Buffer<const n2io::PersistentId>{});
    };
    const auto splitMapsOf = [&splitMapIds](std::uint32_t slot) {
        return entryAt(splitMapIds, slot, n2io::Buffer<const n2io::PersistentId>{});
    };

    // The phase an operand of phase 0's row names for phase `p`: a phase
    // record its own, a main of one phase that phase, any other main its
    // phase p.
    const auto derivedPhase = [&phaseExport](const PhaseRef& first, std::uint16_t p) {
        if (first.phase != 0u || first.expression >= phaseExport.slotsOfExpression.size()) {
            return first.phase;
        }
        return phaseExport.slotsOfExpression[first.expression].size() == 1u ? std::uint16_t{0} : p;
    };
    const auto holdsNoPhase = [&phaseExport](const PhaseRef& ref) {
        return ref.expression < phaseExport.slotsOfExpression.size() &&
               ref.phase >= phaseExport.slotsOfExpression[ref.expression].size();
    };
    // The function type the export writes for phase `slot`: NoOperation where
    // the phase holds none.
    const auto functionTypeOf = [&](std::uint32_t slot, rdf::ExpressionType rdfType) {
        if (slot >= functionTypes.length()) {
            return rdf::ExpressionFunctionType::NoOperation;
        }
        return expressionFunctionTypeToRDF(functionTypes[slot], inputsOf(slot), multipliersOf(slot), rdfType);
    };
    const auto isLeaf = [&](std::uint32_t slot, rdf::ExpressionType rdfType) {
        return functionTypeOf(slot, rdfType) == rdf::ExpressionFunctionType::NoOperation;
    };
    // Whether phase `p`'s row (slot `later`) is the one RDF derives from
    // phase 0's (slot `first`): the same function over the same operands at
    // the derived phases, the same multipliers, split joints and split maps.
    const auto derivesFromFirst = [&](std::uint32_t first, std::uint32_t later, std::uint16_t p, rdf::ExpressionType rdfType) {
        if (isLeaf(first, rdfType) || isLeaf(later, rdfType)) {
            return isLeaf(first, rdfType) && isLeaf(later, rdfType);
        }
        if (functionTypes[first] != functionTypes[later]) {
            return false;
        }
        const auto ia = inputsOf(first);
        const auto ib = inputsOf(later);
        if (ia.length() != ib.length()) {
            return false;
        }
        for (std::uint32_t j = 0; j < ia.length(); ++j) {
            const auto ra = phaseExport.refOfPhase.find(ia[j]);
            if (ra == phaseExport.refOfPhase.end()) {
                return false;
            }
            const PhaseRef expected{phaseExport.refs[ra->second].expression, derivedPhase(phaseExport.refs[ra->second], p)};
            const auto rb = phaseExport.refOfPhase.find(ib[j]);
            if (rb == phaseExport.refOfPhase.end()) {
                // The import reads a null input back where the operand
                // holds no derived phase.
                if (!(ib[j] == n2io::PersistentId{}) || !holdsNoPhase(expected)) {
                    return false;
                }
                continue;
            }
            const PhaseRef got = phaseExport.refs[rb->second];
            if (got.expression != expected.expression || got.phase != expected.phase) {
                return false;
            }
        }
        const auto ma = multipliersOf(first);
        const auto mb = multipliersOf(later);
        if (ma.length() != mb.length()) {
            return false;
        }
        for (std::uint32_t j = 0; j < ma.length(); ++j) {
            const float ua = ma[j];
            const float ub = mb[j];
            if (std::memcmp(&ua, &ub, sizeof(float)) != 0) {
                return false;
            }
        }
        const auto sja = splitJointsOf(first);
        const auto sjb = splitJointsOf(later);
        const auto sma = splitMapsOf(first);
        const auto smb = splitMapsOf(later);
        if (sja.length() != sjb.length() || sma.length() != smb.length()) {
            return false;
        }
        for (std::uint32_t j = 0; j < sja.length(); ++j) {
            if (!(sja[j] == sjb[j])) {
                return false;
            }
        }
        for (std::uint32_t j = 0; j < sma.length(); ++j) {
            if (!(sma[j] == smb[j])) {
                return false;
            }
        }
        return true;
    };

    // Each expression's type and its main record's function, decided once for
    // the function tables' lengths and their writes: the function of phase
    // 0's slot (kNoPhaseSlot for an expression of no phase), at the next index
    // of its type's table, kNoFunction for a type that has no table.
    struct ExpressionFunction {
        rdf::ExpressionType type;
        std::uint32_t slot;
        rdf::ExpressionFunctionType function;
        std::uint16_t index;
    };
    auto expressionFunctions = impl::makeVec<ExpressionFunction>(alloc);
    expressionFunctions.reserve(idsLength);
    std::uint16_t numSplitFunctions = 0u, numSubtractFunctions = 0u, numSumFunctions = 0u;
    for (std::uint16_t g = 0; g < idsLength; ++g) {
        const auto& slots = phaseExport.slotsOfExpression[g];
        ExpressionFunction fn{};
        fn.type = expressionTypeToRDF(fragment, ids[g]);
        fn.slot = slots.empty() ? kNoPhaseSlot : slots[0];
        fn.function = functionTypeOf(fn.slot, fn.type);
        switch (fn.function) {
        case rdf::ExpressionFunctionType::Split:
            fn.index = numSplitFunctions++;
            break;
        case rdf::ExpressionFunctionType::Subtract:
            fn.index = numSubtractFunctions++;
            break;
        case rdf::ExpressionFunctionType::Sum:
            fn.index = numSumFunctions++;
            break;
        case rdf::ExpressionFunctionType::NoOperation:
        case rdf::ExpressionFunctionType::Phase:
        case rdf::ExpressionFunctionType::Unspecified:
        default:
            fn.index = kNoFunction;
            break;
        }
        expressionFunctions.push_back(fn);
    }
    impl::sizeLegacyTable<std::uint16_t>(numSplitFunctions, [&](std::uint16_t last) {
        writer.setSplitExpressionFunctionSplitMapIndices(last, nullptr, 0u);
    });
    impl::sizeLegacyTable<std::uint16_t>(numSubtractFunctions, [&](std::uint16_t last) {
        writer.setSubtractExpressionFunctionMinuendExpressionIndex(last, 0u);
    });
    impl::sizeLegacyTable<std::uint16_t>(numSumFunctions, [&](std::uint16_t last) {
        writer.setSumExpressionFunctionExpressionIndices(last, nullptr, 0u);
    });
    impl::sizeLegacyTable<std::uint16_t>(phaseExport.numPhaseFunctions(), [&](std::uint16_t last) {
        writer.setPhaseExpressionFunctionSourceExpressionIndex(last, 0u);
    });
    // The function of expression `g`'s main record `record`: its type and
    // index, then its operands as RDF expression indices.
    const auto writeFunctionRow = [&](std::uint16_t record, std::uint16_t g, const ExpressionFunction& fn) {
        const std::uint32_t slot = fn.slot;
        const std::uint16_t fi = fn.index;
        writer.setExpressionFunctionType(record, fn.function);
        writer.setExpressionFunctionIndex(record, fi);
        switch (fn.function) {
        case rdf::ExpressionFunctionType::Split: {
            const auto ie = inputsOf(slot);
            const PhaseRef src = phaseExport.refOfInput(ie, 0u, RefSite{"expression", g, "phase", 0u, "input", 0u, false});
            writer.setSplitExpressionFunctionSourceExpressionIndex(fi, phaseExport.indexOf(src));
            const auto sj = splitJointsOf(slot);
            auto sjIdx = impl::makeVec<std::uint16_t>(alloc);
            N2IO_IGNORE_USELESS_CAST_PUSH
            sjIdx.reserve(static_cast<std::size_t>(sj.length()));
            N2IO_IGNORE_USELESS_CAST_POP
            std::uint32_t droppedSplitJoints = 0;
            for (std::uint32_t k = 0; k < sj.length(); ++k) {
                const auto it = splitJointsPidToGlobal.find(sj[k]);
                if (it != splitJointsPidToGlobal.end())
                    sjIdx.push_back(static_cast<std::uint16_t>(it->second));
                else
                    ++droppedSplitJoints;
            }
            reportUnheldReferences(report, "expression", g, " phase 0", "split joint", droppedSplitJoints);
            sjIdx.resize(capReferences(report, "expression", g, " phase 0", "split joint", sjIdx.size()));
            writer.setSplitExpressionFunctionSplitJointsIndices(fi, sjIdx.data(), static_cast<std::uint16_t>(sjIdx.size()));
            const auto sm = splitMapsOf(slot);
            auto smIdx = impl::makeVec<std::uint16_t>(alloc);
            N2IO_IGNORE_USELESS_CAST_PUSH
            smIdx.reserve(static_cast<std::size_t>(sm.length()));
            N2IO_IGNORE_USELESS_CAST_POP
            std::uint32_t droppedSplitMaps = 0;
            for (std::uint32_t k = 0; k < sm.length(); ++k) {
                const auto it = splitMapPidToGlobal.find(sm[k]);
                if (it != splitMapPidToGlobal.end() && it->second < kIndexListSpan)
                    smIdx.push_back(static_cast<std::uint16_t>(it->second));
                else
                    ++droppedSplitMaps;
            }
            reportUnheldReferences(report, "expression", g, " phase 0", "split map", droppedSplitMaps);
            smIdx.resize(capReferences(report, "expression", g, " phase 0", "split map", smIdx.size()));
            writer.setSplitExpressionFunctionSplitMapIndices(fi, smIdx.data(), static_cast<std::uint16_t>(smIdx.size()));
            break;
        }
        case rdf::ExpressionFunctionType::Subtract: {
            const auto ie = inputsOf(slot);
            const auto mu = multipliersOf(slot);
            const PhaseRef minuend = phaseExport.refOfInput(ie, 0u, RefSite{"expression", g, "phase", 0u, "input", 0u, false});
            const PhaseRef subtrahend = phaseExport.refOfInput(ie, 1u, RefSite{"expression", g, "phase", 0u, "input", 1u, false});
            writer.setSubtractExpressionFunctionMinuendExpressionIndex(fi, phaseExport.indexOf(minuend));
            writer.setSubtractExpressionFunctionSubtrahendExpressionIndex(fi, phaseExport.indexOf(subtrahend));
            writer.setSubtractExpressionFunctionMinuendMultiplier(fi, mu[0]);
            writer.setSubtractExpressionFunctionSubtrahendMultiplier(fi, -mu[1]);
            break;
        }
        case rdf::ExpressionFunctionType::Sum: {
            const auto ie = inputsOf(slot);
            auto exprIdx = impl::makeVec<std::uint16_t>(alloc);
            N2IO_IGNORE_USELESS_CAST_PUSH
            exprIdx.reserve(static_cast<std::size_t>(ie.length()));
            N2IO_IGNORE_USELESS_CAST_POP
            for (std::uint32_t k = 0; k < ie.length(); ++k) {
                exprIdx.push_back(
                    phaseExport.indexOf(phaseExport.refOf(ie[k], RefSite{"expression", g, "phase", 0u, "input", k, false})));
            }
            writer.setSumExpressionFunctionExpressionIndices(fi, exprIdx.data(), static_cast<std::uint16_t>(exprIdx.size()));
            const auto mu = multipliersOf(slot);
            auto mult = impl::makeVec<float>(alloc);
            N2IO_IGNORE_USELESS_CAST_PUSH
            mult.reserve(static_cast<std::size_t>(mu.length()));
            N2IO_IGNORE_USELESS_CAST_POP
            for (std::uint32_t k = 0; k < mu.length(); ++k)
                mult.push_back(mu[k]);
            writer.setSumExpressionFunctionMultipliers(fi, mult.data(), static_cast<std::uint16_t>(mult.size()));
            break;
        }
        case rdf::ExpressionFunctionType::NoOperation:
        case rdf::ExpressionFunctionType::Phase:
        case rdf::ExpressionFunctionType::Unspecified:
        default:
            break;
        }
    };

    for (std::uint16_t g = 0; g < idsLength; ++g) {
        const std::uint16_t main = phaseExport.indexOfExpression[g];
        auto name = impl::makeString("", 0u, alloc);
        if (g < names.length()) {
            const auto nm = names[g];
            N2IO_IGNORE_USELESS_CAST_PUSH
            name.assign(nm.data(), static_cast<std::size_t>(nm.length()));
            N2IO_IGNORE_USELESS_CAST_POP
        }
        writer.setExpressionName(main, name.c_str());
        const ExpressionFunction& fn = expressionFunctions[g];
        const rdf::ExpressionType rdfType = fn.type;
        if (g < types.length()) {
            writer.setExpressionType(main, rdfType);
        }
        const auto& slots = phaseExport.slotsOfExpression[g];
        const std::uint16_t numPhases = static_cast<std::uint16_t>(slots.size());
        writer.setExpressionPhaseCount(main, numPhases);
        if (numPhases != 1u) {
            writer.setExpressionExportedToRig(main, false);
            writer.setExpressionControlIndex(main, kNoControl);
        }
        writeFunctionRow(main, g, fn);
        const bool spellsPhases = phaseExport.spellsPhases[g] != 0u;
        for (std::uint16_t p = 0; p < numPhases; ++p) {
            const std::uint32_t slot = slots[p];
            const std::uint16_t record = phaseExport.recordOf(g, p);
            auto recordName = name;
            if (numPhases > 1u && (spellsPhases || p != 0u)) {
                recordName.append(phaseRecordSuffix(p).text);
            }
            if (spellsPhases) {
                writer.setExpressionName(record, recordName.c_str());
                writer.setExpressionType(record, rdf::ExpressionType::Main);
                writer.setExpressionPhaseCount(record, 1u);
                writer.setExpressionFunctionType(record, rdf::ExpressionFunctionType::Phase);
                const std::uint16_t fi = phaseExport.phaseFunctionOf(g, p);
                writer.setExpressionFunctionIndex(record, fi);
                writer.setPhaseExpressionFunctionSourceExpressionIndex(fi, main);
                writer.setPhaseExpressionFunctionSourceExpressionPhase(fi, p);
            }
            if (p != 0u && !derivesFromFirst(slots[0], slot, p, rdfType)) {
                char note[192];
                std::snprintf(note,
                              sizeof(note),
                              "expression %u phase %u: its function row is not the one RDF derives from phase 0's, "
                              "which alone RDF holds; dropped",
                              static_cast<unsigned>(g),
                              static_cast<unsigned>(p));
                addNote(report, Report::Code::ExpressionPhaseFunctionNotDerived, note);
            }
            if (slot < phaseNames.length()) {
                const auto nm = phaseNames[slot];
                if (!namedAs(nm, recordName)) {
                    char note[256];
                    std::snprintf(note,
                                  sizeof(note),
                                  "expression %u phase %u: exported name \"%.*s\" is not its record's name \"%.64s\"; the "
                                  "record's is written",
                                  static_cast<unsigned>(g),
                                  static_cast<unsigned>(p),
                                  impl::printedLength<64>(nm.length()),
                                  nm.data(),
                                  recordName.c_str());
                    addNote(report, Report::Code::ExpressionPhaseNameNotRecordName, note);
                }
            }
            if (record == kNoExpression) {
                continue;
            }
            const bool exported = slot < flags.length() && (flags[slot] & dna3::objectFlags::Exported) != 0u;
            writer.setExpressionExportedToRig(record, exported);
            writer.setExpressionControlIndex(
                record,
                drivingControls.indexOf(entryAt(driving, slot, n2io::PersistentId{}), exported, g, p));
        }
    }
}

bool dna3AnimatedMapToRDF(const dna3::Fragment& fragment,
                          rdf::RigDefinitionWriter& writer,
                          const PhaseExport& phaseExport,
                          Report& report,
                          const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    writer.clearAnimatedMaps();
    const std::uint32_t span = fragment.unitIdSpan();
    auto bindingOf = impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, AnimatedMapBinding>>(alloc);
    for (std::uint32_t L = 0; L < span; ++L) {
        const auto maps = fragment.animatedMaps(L);
        const auto ids = maps.ids();
        const auto textures = maps.textureMapIds();
        const auto masks = maps.textureMaskIds();
        for (n2io::LengthType i = 0; i < ids.length(); ++i) {
            const AnimatedMapBinding binding{entryAt(textures, i, n2io::PersistentId{}), entryAt(masks, i, n2io::PersistentId{})};
            bindingOf.emplace(ids[i], binding);
        }
    }
    const auto tmIdx = buildSingletonPidToIdx([&]() { return fragment.textureMaps(); }, alloc);
    const auto tmskIdx = buildSingletonPidToIdx([&]() { return fragment.textureMasks(); }, alloc);

    struct Record {
        std::uint16_t expression;
        std::uint16_t phase;
        std::uint16_t textureMap;
        pma::Vector<std::uint16_t> masks;
    };
    struct RecordKey {
        std::uint32_t ref;
        n2io::PersistentId textureMap;
        bool operator==(const RecordKey& other) const {
            return ref == other.ref && textureMap == other.textureMap;
        }
    };
    struct RecordKeyHash {
        std::size_t operator()(const RecordKey& k) const {
            const std::uint64_t words[] = {k.ref, k.textureMap.hi, k.textureMap.lo};
            return impl::hashWords(words, 3u);
        }
    };
    auto records = impl::makeVec<Record>(alloc);
    auto recordOf = impl::makeHashed<impl::Map<RecordKey, std::uint32_t, RecordKeyHash>>(alloc);
    std::uint32_t unboundRows = 0u;
    auto unboundChannels = impl::makeHashed<impl::PidIndexMap>(alloc);
    std::uint32_t undrivenRows = 0u;
    std::uint32_t repeatedRows = 0u;
    std::uint32_t bandRows = 0u;
    // The units coarsest first: the order the stored rows were merged in.
    for (std::uint32_t L = span; L-- > 0u;) {
        const auto rows = fragment.animatedMapMappings(L).mappings();
        for (n2io::LengthType r = 0; r < rows.length(); ++r) {
            const dna3::AnimatedMapMapping row = rows[r];
            const auto binding = bindingOf.find(row.animatedMapId);
            const auto texture = binding != bindingOf.end() ? tmIdx.find(binding->second.textureMap) : tmIdx.end();
            const auto mask = binding != bindingOf.end() ? tmskIdx.find(binding->second.mask) : tmskIdx.end();
            if (binding == bindingOf.end() || !isBound(binding->second) || texture == tmIdx.end() || mask == tmskIdx.end()) {
                ++unboundRows;
                const std::uint32_t unused = 0u;
                unboundChannels.emplace(row.animatedMapId, unused);
                continue;
            }
            const auto ref = phaseExport.refOfDrivingControl.find(row.controlId);
            if (ref == phaseExport.refOfDrivingControl.end()) {
                ++undrivenRows;
                continue;
            }
            const RefSite site{"animatedMapMappings", L, "row", static_cast<std::uint32_t>(r), nullptr, 0u, false};
            phaseExport.recordIfShared(row.controlId, site);
            const PhaseRef at = phaseExport.refs[ref->second];
            const RecordKey key{ref->second, binding->second.textureMap};
            const std::uint32_t index = static_cast<std::uint32_t>(records.size());
            const auto found = recordOf.emplace(key, index);
            if (found.second) {
                records.push_back(Record{at.expression,
                                         at.phase,
                                         static_cast<std::uint16_t>(texture->second),
                                         impl::makeVec<std::uint16_t>(alloc)});
            }
            auto& masks = records[found.first->second].masks;
            const auto maskIdx = static_cast<std::uint16_t>(mask->second);
            if (std::find(masks.begin(), masks.end(), maskIdx) != masks.end()) {
                ++repeatedRows;
                continue;
            }
            masks.push_back(maskIdx);
            if (!isIdentityBand(row)) {
                ++bandRows;
            }
        }
    }
    if (records.size() > 0xFFFFu) {
        std::fprintf(stderr,
                     "exportRDFStream: the animated map rows take %zu RDF animated map records, more than "
                     "RDF's index names; the export refuses\n",
                     records.size());
        return false;
    }
    std::stable_sort(records.begin(), records.end(), [](const Record& a, const Record& b) {
        return a.expression != b.expression ? a.expression < b.expression : a.phase < b.phase;
    });
    impl::sizeLegacyTable<std::uint16_t>(records.size(),
                                         [&](std::uint16_t last) { writer.setAnimatedMapTextureMapIndex(last, 0u); });
    for (std::size_t r = 0; r < records.size(); ++r) {
        writer.setAnimatedMapTextureMapIndex(static_cast<std::uint16_t>(r), records[r].textureMap);
        writer.setAnimatedMapTextureMaskIndices(static_cast<std::uint16_t>(r),
                                                records[r].masks.data(),
                                                static_cast<std::uint16_t>(records[r].masks.size()));
    }
    for (std::size_t begin = 0; begin < records.size();) {
        std::size_t end = begin + 1u;
        while (end < records.size() && records[end].expression == records[begin].expression &&
               records[end].phase == records[begin].phase) {
            ++end;
        }
        auto indices = impl::makeVec<std::uint16_t>(alloc);
        indices.reserve(end - begin);
        for (std::size_t r = begin; r < end; ++r) {
            indices.push_back(static_cast<std::uint16_t>(r));
        }
        // A driven phase has a record: OwnRecordShape.
        const std::uint16_t record = phaseExport.recordOf(records[begin].expression, records[begin].phase);
        assert(record != kNoExpression && "dna3AnimatedMapToRDF: an activation of a phase no record carries");
        writer.setExpressionAnimatedMapIndices(record, indices.data(), static_cast<std::uint16_t>(indices.size()));
        begin = end;
    }
    if (!records.empty()) {
        const std::uint16_t numLODs = resolveNumLODs(fragment);
        const auto ordinalOrder = ordinalPids(fragment, dna3::objects::AnimatedMap, alloc);
        const auto rankOf = pidToFormatIdx(animatedMapOrderOf(fragment, Format::DNA, alloc), alloc);
        // The fragment holds DNA's channel table where DNA authored it: an
        // index list with no entry is the ordinal order.
        const bool dnaTableHeld = formatAuthored(fragment, Format::DNA);
        auto perLod = activeRanksPerLod(fragment,
                                        dna3::objects::AnimatedMap,
                                        numLODs,
                                        pidToFormatIdx(ordinalOrder, alloc),
                                        "animatedMaps",
                                        report,
                                        alloc);
        applyFormatLODSets(perLod, ordinalOrder, readFormatLODSets(fragment, Format::RDF, alloc));
        std::uint16_t subsetLods = 0u;
        std::uint16_t firstSubsetLod = 0u;
        std::size_t firstSubsetListed = 0u;
        // The channels active at a LOD that the companion DNA's table does
        // not number: listed at none.
        pma::Vector<std::uint8_t> unranked(ordinalOrder.size(), std::uint8_t{0}, alloc);
        for (std::uint16_t L = 0; L < numLODs; ++L) {
            auto member = impl::makeVec<std::uint16_t>(alloc);
            member.reserve(perLod[L].size());
            for (std::size_t i = 0; i < perLod[L].size(); ++i) {
                const auto r = perLod[L][i];
                if (r >= ordinalOrder.size()) {
                    continue;
                }
                const auto it = rankOf.find(ordinalOrder[r]);
                if (it != rankOf.end()) {
                    member.push_back(it->second);
                } else {
                    unranked[r] = 1u;
                }
            }
            std::sort(member.begin(), member.end());
            if (!dnaTableHeld && !member.empty() && member.size() < ordinalOrder.size()) {
                if (subsetLods == 0u) {
                    firstSubsetLod = L;
                    firstSubsetListed = member.size();
                }
                ++subsetLods;
            }
            writer.setLODAnimatedMapChannelIndices(L, member.data(), static_cast<std::uint16_t>(member.size()));
        }
        if (subsetLods != 0u) {
            char note[288];
            std::snprintf(note,
                          sizeof(note),
                          "animatedMaps: the LOD listing names a subset of the channels at %u LOD(s) (LOD %u: %zu of %zu) by "
                          "this fragment's own channel order; RDF reads it against the companion DNA's channel table, which "
                          "the fragment does not record",
                          static_cast<unsigned>(subsetLods),
                          static_cast<unsigned>(firstSubsetLod),
                          firstSubsetListed,
                          ordinalOrder.size());
            addNote(report, Report::Code::AnimatedMapChannelListingByOwnOrder, note);
        }
        const auto unrankedChannels = static_cast<std::uint32_t>(std::count(unranked.begin(), unranked.end(), std::uint8_t{1}));
        if (unrankedChannels != 0u) {
            char note[224];
            std::snprintf(note,
                          sizeof(note),
                          "animatedMaps: %u channel(s) the companion DNA's channel table does not hold are listed at no LOD; "
                          "the listing indexes that table",
                          static_cast<unsigned>(unrankedChannels));
            addNote(report, Report::Code::AnimatedMapChannelsNotInCompanionDNA, note);
        }
    }
    if (unboundRows != 0u) {
        char note[224];
        std::snprintf(note,
                      sizeof(note),
                      "animatedMaps: %u row(s) drive %u channel(s) without a texture binding; RDF records an activation as a "
                      "texture map and its masks; dropped",
                      static_cast<unsigned>(unboundRows),
                      static_cast<unsigned>(unboundChannels.size()));
        addNote(report, Report::Code::AnimatedMapMappingsWithoutTextureBinding, note);
    }
    if (undrivenRows != 0u) {
        char note[224];
        std::snprintf(note,
                      sizeof(note),
                      "animatedMaps: %u row(s) whose control drives no exported phase; RDF records an activation per "
                      "expression phase; dropped",
                      static_cast<unsigned>(undrivenRows));
        addNote(report, Report::Code::AnimatedMapMappingsControlDrivesNoPhase, note);
    }
    if (repeatedRows != 0u) {
        char note[224];
        std::snprintf(note,
                      sizeof(note),
                      "animatedMaps: %u further row(s) of a (control, channel) pair - its band's other intervals; RDF records "
                      "an activation once, without a band; dropped",
                      static_cast<unsigned>(repeatedRows));
        addNote(report, Report::Code::AnimatedMapBandFurtherIntervals, note);
    }
    if (bandRows != 0u) {
        char note[224];
        std::snprintf(note,
                      sizeof(note),
                      "animatedMaps: %u row(s) carry a band other than the identity band (from 0 to 1, slope 1, cut 0); RDF "
                      "records an activation without a band; the band is dropped",
                      static_cast<unsigned>(bandRows));
        addNote(report, Report::Code::AnimatedMapBandNotIdentity, note);
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

void dna3ExpressionRegionsToRDF(const dna3::Fragment& fragment,
                                rdf::RigDefinitionWriter& writer,
                                const PhaseExport& phaseExport,
                                const PartExport& partExport,
                                Report& report,
                                const pma::PolyAllocator<char>& alloc) {
    const auto ids = fragment.expressions().ids();
    const std::uint16_t length = static_cast<std::uint16_t>(ids.length());
    if (length == 0u)
        return;
    const auto regionToGlobal = heldPidToGlobal(fragment.parts().ids(), partExport.regionSlots, alloc);
    const auto phaseIds = fragment.expressionPhases().ids();
    // The held regions listing each phase slot, ascending and each once,
    // and how many listings of the slot are on a part RDF holds as no
    // region.
    N2IO_IGNORE_USELESS_CAST_PUSH
    pma::Vector<pma::Vector<std::uint16_t>> regionsOfSlot(static_cast<std::size_t>(phaseIds.length()),
                                                          impl::makeVec<std::uint16_t>(alloc),
                                                          alloc);
    pma::Vector<std::uint32_t> droppedOfSlot(static_cast<std::size_t>(phaseIds.length()), 0u, alloc);
    N2IO_IGNORE_USELESS_CAST_POP
    const auto members = fragment.partMembers();
    const auto partIds = members.partIds();
    const auto objectTypes = members.objectTypes();
    const auto lists = members.memberIds();
    for (n2io::LengthType e = 0; e < partIds.length() && e < objectTypes.length() && e < lists.length(); ++e) {
        if (objectTypes[e] != kRegionKind.listed) {
            continue;
        }
        const auto region = regionToGlobal.find(partIds[e]);
        const auto list = lists[e];
        for (n2io::LengthType k = 0; k < list.length(); ++k) {
            const auto slot = phaseIds.slot(list[k]);
            if (slot == n2io::kInvalidSlot || slot >= regionsOfSlot.size()) {
                continue;
            }
            if (region != regionToGlobal.end()) {
                regionsOfSlot[static_cast<std::size_t>(slot)].push_back(static_cast<std::uint16_t>(region->second));
            } else {
                ++droppedOfSlot[static_cast<std::size_t>(slot)];
            }
        }
    }
    for (auto& regions : regionsOfSlot) {
        std::sort(regions.begin(), regions.end());
        regions.erase(std::unique(regions.begin(), regions.end()), regions.end());
    }
    const auto ownRecordRead = phasedOwnRecordsRDFReadsRegionsOf(fragment, alloc);
    auto mainRegions = impl::makeVec<std::uint16_t>(alloc);
    for (std::uint16_t g = 0; g < length; ++g) {
        const auto& slots = phaseExport.slotsOfExpression[g];
        const std::uint16_t numPhases = static_cast<std::uint16_t>(slots.size());
        mainRegions.clear();
        for (std::uint16_t p = 0; p < numPhases; ++p) {
            const std::uint32_t slot = slots[p];
            if (slot >= regionsOfSlot.size()) {
                continue;
            }
            if (droppedOfSlot[slot] != 0u) {
                char note[160];
                std::snprintf(note,
                              sizeof(note),
                              "expression %u phase %u: %u part(s) listing it are no region RDF holds; dropped",
                              static_cast<unsigned>(g),
                              static_cast<unsigned>(p),
                              droppedOfSlot[slot]);
                addNote(report, Report::Code::ExpressionPhasePartsNotRDFRegions, note);
            }
            const auto& regions = regionsOfSlot[slot];
            const std::uint16_t record = phaseExport.recordOf(g, p);
            if (record == kNoExpression) {
                // A phase a part lists has a record: OwnRecordShape.
                assert(regions.empty() && "dna3ExpressionRegionsToRDF: a region of a phase no record carries");
                continue;
            }
            for (const std::uint16_t index : regions) {
                if (std::find(mainRegions.begin(), mainRegions.end(), index) == mainRegions.end()) {
                    mainRegions.push_back(index);
                }
            }
            writer.setExpressionRegionIndices(record, regions.data(), static_cast<std::uint16_t>(regions.size()));
        }
        if (numPhases > 1u && g < ownRecordRead.size() && ownRecordRead[g] != 0u) {
            writer.setExpressionRegionIndices(phaseExport.indexOfExpression[g],
                                              mainRegions.data(),
                                              static_cast<std::uint16_t>(mainRegions.size()));
        }
    }
}

void dna3ExpressionMeshDeformationToRDF(const dna3::Fragment& fragment,
                                        rdf::RigDefinitionWriter& writer,
                                        const PhaseExport& phaseExport,
                                        Report& report,
                                        const pma::PolyAllocator<char>& alloc) {
    const auto meshPidToGlobal = buildRDFMeshPidToGlobal(fragment, alloc);
    const auto phaseIds = fragment.expressionPhases().ids();
    N2IO_IGNORE_USELESS_CAST_PUSH
    pma::Vector<pma::Vector<RDFMeshDeformation>> listedOfSlot(static_cast<std::size_t>(phaseIds.length()),
                                                              impl::makeVec<RDFMeshDeformation>(alloc),
                                                              alloc);
    N2IO_IGNORE_USELESS_CAST_POP
    const std::uint32_t chunkSpan = fragment.unitIdSpan();
    for (std::uint32_t chunk = 0; chunk < chunkSpan; ++chunk) {
        const auto entries = fragment.expressionPhaseMeshDeformations(chunk).deformations();
        for (std::uint32_t i = 0; i < entries.length(); ++i) {
            const auto entry = entries[i];
            const auto slot = phaseIds.slot(entry.expressionPhaseId);
            const auto mit = meshPidToGlobal.find(entry.meshId);
            if (slot == n2io::kInvalidSlot || slot >= listedOfSlot.size() || mit == meshPidToGlobal.end())
                continue;
            listedOfSlot[static_cast<std::size_t>(slot)].push_back(
                RDFMeshDeformation{static_cast<std::uint16_t>(mit->second), deformationTypeToRDF(entry.deformationType)});
        }
    }
    for (auto& listed : listedOfSlot) {
        std::stable_sort(listed.begin(), listed.end(), [](const RDFMeshDeformation& a, const RDFMeshDeformation& b) {
            return a.mesh < b.mesh;
        });
    }
    auto meshes = impl::makeVec<std::uint16_t>(alloc);
    auto types = impl::makeVec<rdf::DeformationType>(alloc);
    const auto write = [&writer, &meshes, &types](std::uint16_t record, const pma::Vector<RDFMeshDeformation>& listed) {
        if (listed.empty())
            return;
        meshes.clear();
        types.clear();
        for (const RDFMeshDeformation& listing : listed) {
            meshes.push_back(listing.mesh);
            types.push_back(listing.type);
        }
        writer.setExpressionMeshIndices(record, meshes.data(), static_cast<std::uint16_t>(meshes.size()));
        writer.setExpressionMeshDeformationTypes(record, types.data(), static_cast<std::uint16_t>(types.size()));
    };
    auto together = impl::makeVec<RDFMeshDeformation>(alloc);
    const std::uint16_t numExprs = static_cast<std::uint16_t>(phaseExport.indexOfExpression.size());
    for (std::uint16_t g = 0; g < numExprs; ++g) {
        const auto& slots = phaseExport.slotsOfExpression[g];
        const std::uint16_t numPhases = static_cast<std::uint16_t>(slots.size());
        together.clear();
        for (std::uint16_t p = 0; p < numPhases; ++p) {
            if (slots[p] < listedOfSlot.size()) {
                foldMeshDeformations(together, listedOfSlot[slots[p]]);
            }
        }
        for (std::uint16_t p = 0; p < numPhases; ++p) {
            if (slots[p] < listedOfSlot.size() && !(listedOfSlot[slots[p]] == together)) {
                char note[224];
                std::snprintf(note,
                              sizeof(note),
                              "expression %u phase %u: lists other mesh deformations than the expression's phases list "
                              "together; RDF's phases share one list, so that list is written on its record",
                              static_cast<unsigned>(g),
                              static_cast<unsigned>(p));
                addNote(report, Report::Code::ExpressionPhaseMeshDeformationsNotShared, note);
            }
            const std::uint16_t record = phaseExport.recordOf(g, p);
            if (record != kNoExpression) {
                write(record, together);
            }
        }
        if (numPhases > 1u) {
            write(phaseExport.indexOfExpression[g], together);
        }
    }
}

namespace {

// RDF's PSD layer (rdf PSDDefinitionReader.h) is not stored; it follows from
// the complex Combines' input sets. A complex Combine stores only its base
// expressions - RDF applies a definition's corrective wherever that
// definition's input set is a strict subset of another complex's inputs
// (rdf CachedCalculatedData.h, keyed by sorted EXPRESSION indices, subsets
// of at least two). So: base expressions are layer 0, a definition whose
// complex phase resolves is at least layer 1, and one whose Combine inputs
// strictly contain a layer-k definition's inputs is layer k + 1. Strict
// inclusion is a partial order, so ascending input count needs no cycle
// guard. Per definition index (== psdDefinitions slot).
pma::Vector<std::uint16_t> psdDefinitionLayers(const dna3::Fragment& fragment,
                                               const PhaseExport& phaseExport,
                                               const pma::PolyAllocator<char>& alloc) {
    const auto pd = fragment.psdDefinitions();
    const auto cx = pd.complexExpressionPhaseIds();
    const auto length = pd.ids().length();
    const auto phaseSlotOf = buildSingletonPidToIdx([&]() { return fragment.expressionPhases(); }, alloc);
    const auto functionTypes = fragment.expressionPhases().functionTypes();
    const auto inputPhaseIds = fragment.expressionPhases().inputPhaseIds();

    pma::Vector<std::uint16_t> layers(static_cast<std::size_t>(length), 0u, alloc);
    auto inputs = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);  // sorted Combine input expressions
    inputs.resize(static_cast<std::size_t>(length));
    auto order = impl::makeVec<std::uint32_t>(alloc);
    for (std::uint32_t g = 0; g < length && g < cx.length(); ++g) {
        const auto sIt = phaseSlotOf.find(cx[g]);
        if (sIt == phaseSlotOf.end())
            continue;
        layers[g] = 1u;
        if (sIt->second >= functionTypes.length() || sIt->second >= inputPhaseIds.length())
            continue;
        if (functionTypes[sIt->second] != dna3::ExpressionFunctionType::Combine)
            continue;
        const auto ie = inputPhaseIds[sIt->second];
        for (std::uint32_t k = 0; k < ie.length(); ++k) {
            const auto rIt = phaseExport.refOfPhase.find(ie[k]);
            if (rIt != phaseExport.refOfPhase.end())
                inputs[g].push_back(phaseExport.refs[rIt->second].expression);
        }
        std::sort(inputs[g].begin(), inputs[g].end());
        if (inputs[g].size() >= 2u)
            order.push_back(g);
    }
    std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) { return inputs[a].size() < inputs[b].size(); });
    for (std::size_t i = 0; i < order.size(); ++i) {
        const std::uint32_t g = order[i];
        for (std::size_t j = 0; j < i; ++j) {
            const std::uint32_t h = order[j];
            if (inputs[h].size() >= inputs[g].size())
                break;
            if (std::includes(inputs[g].begin(), inputs[g].end(), inputs[h].begin(), inputs[h].end()))
                layers[g] = std::max(layers[g], static_cast<std::uint16_t>(layers[h] + 1u));
        }
    }
    return layers;
}

}  // namespace

void dna3PSDDefinitionToRDF(const dna3::Fragment& fragment,
                            std::uint16_t /*numLODs*/,
                            rdf::RigDefinitionWriter& writer,
                            const PhaseExport& phaseExport,
                            const pma::PolyAllocator<char>& alloc) {
    const auto pd = fragment.psdDefinitions();
    const auto names = pd.names();
    const std::uint16_t length = static_cast<std::uint16_t>(names.length());
    writer.clearPSDDefinitions();
    if (length == 0u)
        return;

    const auto layers = psdDefinitionLayers(fragment, phaseExport, alloc);

    const auto cx = pd.complexExpressionPhaseIds();
    const auto tg = pd.targetExpressionPhaseIds();
    const auto co = pd.correctiveExpressionPhaseIds();
    impl::sizeLegacyTable<std::uint16_t>(length, [&](std::uint16_t last) { writer.setPSDDefinitionName(last, ""); });
    for (std::uint16_t g = 0; g < length; ++g) {
        const auto nm = names[g];
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto s = impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        writer.setPSDDefinitionName(g, s.c_str());
        writer.setPSDDefinitionLayer(g, g < layers.size() ? layers[g] : std::uint16_t{0});
        if (g < cx.length()) {
            const PhaseRef r =
                phaseExport.refOf(cx[g], RefSite{"psdDefinition", g, "complex", kSingularSlot, nullptr, 0u, false});
            writer.setPSDDefinitionComplexExpressionIndex(g, phaseExport.indexOf(r));
        }
        if (g < tg.length()) {
            const PhaseRef r = phaseExport.refOf(tg[g], RefSite{"psdDefinition", g, "target", kSingularSlot, nullptr, 0u, false});
            writer.setPSDDefinitionTargetExpressionIndex(g, phaseExport.indexOf(r));
        }
        if (g < co.length()) {
            const PhaseRef r =
                phaseExport.refOf(co[g], RefSite{"psdDefinition", g, "corrective", kSingularSlot, nullptr, 0u, false});
            writer.setPSDDefinitionCorrectiveExpressionIndex(g, phaseExport.indexOf(r));
        }
    }
}

void dna3PSDNetToRDF(const dna3::Fragment& fragment,
                     rdf::RigDefinitionWriter& writer,
                     const PhaseExport& phaseExport,
                     Report& report,
                     const pma::PolyAllocator<char>& alloc) {
    writer.clearPSDNets();

    const auto entries = psdNetRefsOf(fragment, Format::RDF, &report, alloc);
    if (entries.empty())
        return;

    const auto psdDefPidToGlobal = buildSingletonPidToIdx([&]() { return fragment.psdDefinitions(); }, alloc);
    if (psdDefPidToGlobal.empty()) {
        char note[160];
        std::snprintf(note,
                      sizeof(note),
                      "psdDefinitions: the fragment holds none and RDF reads one per PSD net; %u nets written with definition "
                      "index 0",
                      static_cast<unsigned>(entries.size()));
        addNote(report, Report::Code::PSDDefinitionsAbsent, note);
    }

    auto recordedNames = impl::makeVec<impl::String>(alloc);
    tryReadFormatOrderNames(fragment, Format::RDF, objects::PSDNet, recordedNames, alloc);
    const auto nameSlotOf = pidToFormatIdx(psdNetOrderOf(fragment, Format::RDF, alloc), alloc);
    const auto formatNames = readFormatNames(fragment, Format::RDF, alloc);
    const auto netNameOf = [&](const LODDomainEntry& e) {
        const auto slot = nameSlotOf.find(e.pid);
        if (slot != nameSlotOf.end() && slot->second < recordedNames.size()) {
            return recordedNames[slot->second];
        }
        const auto stated = formatNames.find(e.pid);
        if (stated != formatNames.end()) {
            return stated->second;
        }
        const auto names = fragment.psdControls(static_cast<std::uint32_t>(e.chunk)).names();
        const auto nm = entryAt(names, e.slot, n2io::Buffer<const char>{});
        N2IO_IGNORE_USELESS_CAST_PUSH
        return impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
    };

    // Net inputs and the output PSDControl are stored control-space; RDF
    // wants (expression, phase) refs. Control -> phase inverts through the
    // phases' driving controls.
    impl::sizeLegacyTable<std::uint16_t>(entries.size(), [&](std::uint16_t last) { writer.setPSDNetName(last, ""); });
    const auto unnumbered = unnumberedObjects(fragment, Format::RDF, kBufferControlTypes, alloc);
    DerivedPSDDefinitions derivedDefinitions{alloc};
    dna3algo::psdDefinitions(fragment, &derivedDefinitions, alloc.getMemoryResource());
    for (std::size_t gi = 0; gi < entries.size(); ++gi) {
        const auto& e = entries[gi];
        const std::uint16_t g = static_cast<std::uint16_t>(gi);
        const auto psdControls = fragment.psdControls(static_cast<std::uint32_t>(e.chunk));
        writer.setPSDNetName(g, netNameOf(e).c_str());

        const auto ib = psdInputControlsOf(psdControls, e.slot);
        const auto namesUnnumbered = [&](std::uint32_t k) { return k < ib.length() && unnumbered.count(ib[k]) != 0u; };
        auto inExpr = impl::makeVec<std::uint16_t>(alloc);
        N2IO_IGNORE_USELESS_CAST_PUSH
        inExpr.reserve(static_cast<std::size_t>(ib.length()));
        N2IO_IGNORE_USELESS_CAST_POP
        impl::DroppedIndices unnumberedInputs;
        for (std::uint32_t k = 0; k < ib.length(); ++k) {
            if (namesUnnumbered(k)) {
                unnumberedInputs.add(k);
                continue;
            }
            inExpr.push_back(
                phaseExport.indexOf(phaseExport.refOfControl(ib[k], RefSite{"psdNet", g, "input", k, nullptr, 0u, false})));
        }
        writer.setPSDNetInputExpressionIndices(g, inExpr.data(), static_cast<std::uint16_t>(inExpr.size()));

        const auto mb = psdMultipliersOf(psdControls, e.slot);
        auto vals = impl::makeVec<float>(alloc);
        N2IO_IGNORE_USELESS_CAST_PUSH
        vals.reserve(static_cast<std::size_t>(mb.length()));
        N2IO_IGNORE_USELESS_CAST_POP
        for (std::uint32_t k = 0; k < mb.length(); ++k) {
            if (!namesUnnumbered(k)) {
                vals.push_back(mb[k]);
            }
        }
        writer.setPSDNetValues(g, vals.data(), static_cast<std::uint16_t>(vals.size()));
        impl::reportUnresolvedMembers(report,
                                      "psdNet",
                                      g,
                                      "input controls",
                                      unnumberedInputs,
                                      " with their multipliers",
                                      Report::Code::ReferencesNameNoExportedObject);

        {
            const PhaseRef r = phaseExport.refOfControl(e.pid, RefSite{"psdNet", g, "output", kSingularSlot, nullptr, 0u, false});
            writer.setPSDNetOutputExpressionIndex(g, phaseExport.indexOf(r));
        }
        const auto derived = derivedDefinitions.of(e.pid);
        const auto dit = psdDefPidToGlobal.find(derived);
        if (lostReference(dit != psdDefPidToGlobal.end(), derived, !psdDefPidToGlobal.empty())) {
            char note[160];
            std::snprintf(note,
                          sizeof(note),
                          "psdNet %u definition: the control's output derives no PSD definition RDF holds; written as 0",
                          g);
            addNote(report, Report::Code::PSDNetDefinitionUnderived, note);
        }
        writer.setPSDNetPSDDefinitionIndex(g, static_cast<std::uint16_t>(dit != psdDefPidToGlobal.end() ? dit->second : 0u));
    }
}

static const char* twistAxisName(dna3::TwistAxis axis) {
    switch (axis) {
    case dna3::TwistAxis::X:
        return "X";
    case dna3::TwistAxis::Y:
        return "Y";
    case dna3::TwistAxis::Z:
        return "Z";
    case dna3::TwistAxis::Invalid:
    default:
        return "Invalid";
    }
}

static n2io::LengthType numLostTwistWeights(const dna3::Fragment& fragment, const pma::Vector<TwistSwingEntry>& pieces) {
    n2io::LengthType total = 0;
    for (std::size_t p = 0; p < pieces.size(); ++p) {
        const auto weights =
            entryAt(fragment.twists(pieces[p].chunk).blendWeights(), pieces[p].index, n2io::Buffer<const dna3::TwistWeight>{});
        for (n2io::LengthType k = 0; k < weights.length(); ++k) {
            const dna3::TwistWeight weight = weights[k];
            total += (weight.positive == kRDFBlendWeight && weight.negative == kRDFBlendWeight) ? 0u : 1u;
        }
    }
    return total;
}

static n2io::LengthType numLostSwingWeights(const dna3::Fragment& fragment, const pma::Vector<TwistSwingEntry>& pieces) {
    n2io::LengthType total = 0;
    for (std::size_t p = 0; p < pieces.size(); ++p) {
        const auto weights =
            entryAt(fragment.swings(pieces[p].chunk).blendWeights(), pieces[p].index, n2io::Buffer<const float>{});
        for (n2io::LengthType k = 0; k < weights.length(); ++k) {
            total += weights[k] == kRDFBlendWeight ? 0u : 1u;
        }
    }
    return total;
}

// RDF holds no axis: a setup carrying one, or a lost weight, is one Loss entry.
static void
reportTwistSwingDrop(Report& report, const char* kind, std::uint16_t index, dna3::TwistAxis axis, n2io::LengthType numWeights) {
    if (axis == dna3::TwistAxis::Invalid && numWeights == 0u) {
        return;
    }
    char note[160];
    std::snprintf(note,
                  sizeof(note),
                  "%s %u: axis %s and %u blend weights other than %g; RDF holds neither, so they are dropped",
                  kind,
                  static_cast<unsigned>(index),
                  twistAxisName(axis),
                  static_cast<unsigned>(numWeights),
                  static_cast<double>(kRDFBlendWeight));
    addNote(report, Report::Code::TwistSwingAxisAndBlendWeightsNotDefault, note);
}

void dna3TwistToRDF(const dna3::Fragment& fragment,
                    rdf::RigDefinitionWriter& writer,
                    Report& report,
                    const pma::PolyAllocator<char>& alloc) {
    writer.clearTwists();
    const auto jointPidToGlobal = pidToFormatIdx(jointOrderOf(fragment, Format::RDF, alloc), alloc);
    // Returns the references that resolve to no RDF joint (dropped).
    const auto resolve = [&](const n2io::Buffer<const n2io::PersistentId>& row, pma::Vector<std::uint16_t>& out) {
        std::uint32_t dropped = 0;
        for (std::uint32_t k = 0; k < row.length(); ++k) {
            const auto it = jointPidToGlobal.find(row[k]);
            if (it != jointPidToGlobal.end()) {
                out.push_back(it->second);
            } else {
                ++dropped;
            }
        }
        return dropped;
    };
    // RDF holds no form: the one its consumer re-derives from swing sharing -
    // the same input joint indices in order, as written - is the one applied,
    // so any other stored form is lost.
    // The swing setups as dna3SwingToRDF writes them: one input list per setup.
    auto swingInputLists = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);
    {
        const auto swingSetups = legacySwingSetups(fragment, Format::RDF, ShortSetupKey::NoEntry, alloc);
        for (std::size_t s = 0; s < swingSetups.size(); ++s) {
            const TwistSwingEntry& first = swingSetups[s].pieces[0];
            swingInputLists.push_back(impl::makeVec<std::uint16_t>(alloc));
            resolve(entryAt(fragment.swings(first.chunk).inputJointIds(), first.index, n2io::Buffer<const n2io::PersistentId>{}),
                    swingInputLists.back());
        }
    }
    const auto sharesSwingInputs = [&swingInputLists](const pma::Vector<std::uint16_t>& in) {
        for (std::size_t s = 0; s < swingInputLists.size() && !in.empty(); ++s) {
            const pma::Vector<std::uint16_t>& swingIn = swingInputLists[s];
            if (swingIn.size() == in.size() && std::equal(in.begin(), in.end(), swingIn.begin())) {
                return true;
            }
        }
        return false;
    };
    const auto setups = legacyTwistSetups(fragment, Format::RDF, ShortSetupKey::NoEntry, alloc);
    impl::sizeLegacyTable<std::uint16_t>(setups.size(),
                                         [&](std::uint16_t last) { writer.setTwistInputJointIndices(last, nullptr, 0u); });
    for (std::size_t s = 0; s < setups.size(); ++s) {
        const auto& pieces = setups[s].pieces;
        const std::uint16_t index = static_cast<std::uint16_t>(s);
        const auto first = fragment.twists(pieces[0].chunk);
        auto in = impl::makeVec<std::uint16_t>(alloc);
        std::uint32_t unresolved =
            resolve(entryAt(first.inputJointIds(), pieces[0].index, n2io::Buffer<const n2io::PersistentId>{}), in);
        reportTwistSwingDrop(report,
                             "twist",
                             index,
                             entryAt(first.axes(), pieces[0].index, dna3::TwistAxis::Invalid),
                             numLostTwistWeights(fragment, pieces));
        const dna3::BlendType derived = sharesSwingInputs(in) ? dna3::BlendType::CounterRotation : dna3::BlendType::Direct;
        const dna3::BlendType stored = entryAt(first.forms(), pieces[0].index, dna3::BlendType::Invalid);
        if (stored != derived) {
            char note[200];
            std::snprintf(note,
                          sizeof(note),
                          "twist %u: form %s; RDF holds no form and its consumer re-derives %s from swing sharing, so the "
                          "stored form is dropped",
                          static_cast<unsigned>(index),
                          blendFormName(stored),
                          blendFormName(derived));
            addNote(report, Report::Code::TwistSwingFormNotConsumerForm, note);
        }
        writer.setTwistInputJointIndices(index, in.data(), static_cast<std::uint16_t>(in.size()));
        auto out = impl::makeVec<std::uint16_t>(alloc);
        for (std::size_t p = 0; p < pieces.size(); ++p) {
            unresolved += resolve(entryAt(fragment.twists(pieces[p].chunk).outputJointIds(),
                                          pieces[p].index,
                                          n2io::Buffer<const n2io::PersistentId>{}),
                                  out);
        }
        reportUnresolvedJoints(report, "twist", index, unresolved);
        writer.setTwistOutputJointIndices(index, out.data(), static_cast<std::uint16_t>(out.size()));
    }
}

void dna3SwingToRDF(const dna3::Fragment& fragment,
                    rdf::RigDefinitionWriter& writer,
                    Report& report,
                    const pma::PolyAllocator<char>& alloc) {
    writer.clearSwings();
    const auto jointPidToGlobal = pidToFormatIdx(jointOrderOf(fragment, Format::RDF, alloc), alloc);
    const auto resolve = [&](const n2io::Buffer<const n2io::PersistentId>& row, pma::Vector<std::uint16_t>& out) {
        std::uint32_t dropped = 0;
        for (std::uint32_t k = 0; k < row.length(); ++k) {
            const auto it = jointPidToGlobal.find(row[k]);
            if (it != jointPidToGlobal.end()) {
                out.push_back(it->second);
            } else {
                ++dropped;
            }
        }
        return dropped;
    };
    const auto setups = legacySwingSetups(fragment, Format::RDF, ShortSetupKey::NoEntry, alloc);
    impl::sizeLegacyTable<std::uint16_t>(setups.size(),
                                         [&](std::uint16_t last) { writer.setSwingInputJointIndices(last, nullptr, 0u); });
    for (std::size_t s = 0; s < setups.size(); ++s) {
        const auto& pieces = setups[s].pieces;
        const std::uint16_t index = static_cast<std::uint16_t>(s);
        reportTwistSwingDrop(report,
                             "swing",
                             index,
                             entryAt(fragment.swings(pieces[0].chunk).axes(), pieces[0].index, dna3::TwistAxis::Invalid),
                             numLostSwingWeights(fragment, pieces));
        const dna3::BlendType stored =
            entryAt(fragment.swings(pieces[0].chunk).forms(), pieces[0].index, dna3::BlendType::Invalid);
        if (stored != dna3::BlendType::CounterRotation) {
            char note[200];
            std::snprintf(note,
                          sizeof(note),
                          "swing %u: form %s; RDF holds no form and its consumer applies CounterRotation, so the stored form "
                          "is dropped",
                          static_cast<unsigned>(index),
                          blendFormName(stored));
            addNote(report, Report::Code::TwistSwingFormNotConsumerForm, note);
        }
        auto in = impl::makeVec<std::uint16_t>(alloc);
        std::uint32_t unresolved = resolve(
            entryAt(fragment.swings(pieces[0].chunk).inputJointIds(), pieces[0].index, n2io::Buffer<const n2io::PersistentId>{}),
            in);
        writer.setSwingInputJointIndices(index, in.data(), static_cast<std::uint16_t>(in.size()));
        auto out = impl::makeVec<std::uint16_t>(alloc);
        for (std::size_t p = 0; p < pieces.size(); ++p) {
            unresolved += resolve(entryAt(fragment.swings(pieces[p].chunk).outputJointIds(),
                                          pieces[p].index,
                                          n2io::Buffer<const n2io::PersistentId>{}),
                                  out);
        }
        reportUnresolvedJoints(report, "swing", index, unresolved);
        writer.setSwingOutputJointIndices(index, out.data(), static_cast<std::uint16_t>(out.size()));
    }
}

void dna3RBFPoseToRDF(const dna3::Fragment& fragment,
                      rdf::RigDefinitionWriter& writer,
                      const PhaseExport& phaseExport,
                      const pma::PolyAllocator<char>& alloc) {
    const auto poseRefs = rbfPoseRefsOf(fragment, alloc);
    const std::uint16_t numRBFPoses = static_cast<std::uint16_t>(poseRefs.size());
    writer.clearRBFPoses();
    if (numRBFPoses == 0u)
        return;

    const auto rawCtlToGlobal = pidToFormatIdx(rawControlOrderOf(fragment, Format::RDF, alloc), alloc);

    impl::sizeLegacyTable<std::uint16_t>(numRBFPoses, [&](std::uint16_t last) { writer.setRBFPoseName(last, ""); });
    for (std::uint16_t g = 0; g < numRBFPoses; ++g) {
        const auto& ref = poseRefs[g];
        const auto pv = fragment.rbfPoses(static_cast<std::uint32_t>(ref.chunk));
        const auto names = pv.names();
        const auto ins = pv.inputControlIds();
        const auto outs = pv.outputRBFControlIds();
        const auto nm = entryAt(names, ref.slot, n2io::Buffer<const char>{});
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto s = impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        writer.setRBFPoseName(g, s.c_str());
        {
            const auto row = entryAt(ins, ref.slot, n2io::Buffer<const n2io::PersistentId>{});
            auto arr = impl::makeVec<std::uint16_t>(alloc);
            N2IO_IGNORE_USELESS_CAST_PUSH
            arr.reserve(static_cast<std::size_t>(row.length()));
            N2IO_IGNORE_USELESS_CAST_POP
            for (std::uint32_t k = 0; k < row.length(); ++k) {
                const auto it = rawCtlToGlobal.find(row[k]);
                if (it == rawCtlToGlobal.end()) {
                    phaseExport.record(RefSite{"rbfPose", g, "input", k, nullptr, 0u, false},
                                       Report::Code::RBFPoseInputNotRawControl,
                                       "control is no raw control the export lists; dropped");
                    continue;
                }
                arr.push_back(it->second);
            }
            writer.setRBFPoseInputRawControlIndices(g, arr.data(), static_cast<std::uint16_t>(arr.size()));
        }
        {
            const auto row = entryAt(outs, ref.slot, n2io::Buffer<const n2io::PersistentId>{});
            auto arr = impl::makeVec<std::uint16_t>(alloc);
            N2IO_IGNORE_USELESS_CAST_PUSH
            arr.reserve(static_cast<std::size_t>(row.length()));
            N2IO_IGNORE_USELESS_CAST_POP
            for (std::uint32_t k = 0; k < row.length(); ++k) {
                const RefSite site{"rbfPose", g, "output", k, nullptr, 0u, true};
                // Pose outputs name the driven control; RDF wants the record
                // of the phase it drives.
                const auto driven = phaseExport.refOfDrivingControl.find(row[k]);
                if (driven == phaseExport.refOfDrivingControl.end()) {
                    phaseExport.record(site,
                                       Report::Code::RBFPoseOutputDrivesNoExpression,
                                       "control drives no exported expression; dropped");
                    continue;
                }
                phaseExport.recordIfShared(row[k], site);
                arr.push_back(phaseExport.indexOf(phaseExport.refs[driven->second]));
            }
            writer.setRBFPoseOutputExpressionIndices(g, arr.data(), static_cast<std::uint16_t>(arr.size()));
        }
    }
}

namespace {

// The columns of one chunk's solvers.
struct SolverColumns {
    using Solvers = dna3::RBFSolvers<dna3::ReadOnly>;

    decltype(std::declval<const Solvers&>().names()) names;
    decltype(std::declval<const Solvers&>().solverTypes()) solverTypes;
    decltype(std::declval<const Solvers&>().distanceMethods()) distanceMethods;
    decltype(std::declval<const Solvers&>().functionTypes()) functionTypes;
    decltype(std::declval<const Solvers&>().jointIds()) jointIds;
    decltype(std::declval<const Solvers&>().attributes()) attributes;
    decltype(std::declval<const Solvers&>().rbfPoseIds()) rbfPoseIds;
    decltype(std::declval<const Solvers&>().normalizeMethods()) normalizeMethods;
    decltype(std::declval<const Solvers&>().automaticRadiusModes()) automaticRadiusModes;
    decltype(std::declval<const Solvers&>().axes()) axes;
    decltype(std::declval<const Solvers&>().radii()) radii;
    decltype(std::declval<const Solvers&>().weightThresholds()) weightThresholds;
    decltype(std::declval<const Solvers&>().deltas()) deltas;

    explicit SolverColumns(const Solvers& solvers) :
        names{solvers.names()},
        solverTypes{solvers.solverTypes()},
        distanceMethods{solvers.distanceMethods()},
        functionTypes{solvers.functionTypes()},
        jointIds{solvers.jointIds()},
        attributes{solvers.attributes()},
        rbfPoseIds{solvers.rbfPoseIds()},
        normalizeMethods{solvers.normalizeMethods()},
        automaticRadiusModes{solvers.automaticRadiusModes()},
        axes{solvers.axes()},
        radii{solvers.radii()},
        weightThresholds{solvers.weightThresholds()},
        deltas{solvers.deltas()} {
    }
};

// The solver columns of each chunk, read once, at the chunk's first solver:
// a column read looks its table up anew, and RDF's order runs across the
// chunks.
class SolverColumnsByChunk {
public:
    SolverColumnsByChunk(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) :
        fragment_{&fragment},
        read_{impl::makeVec<ChunkColumns>(alloc)} {
    }

    // Stands until the next call.
    const SolverColumns& of(std::uint16_t chunk) {
        for (const ChunkColumns& read : read_) {
            if (read.chunk == chunk) {
                return read.columns;
            }
        }
        read_.push_back(ChunkColumns{chunk, SolverColumns{fragment_->rbfSolvers(static_cast<std::uint32_t>(chunk))}});
        return read_.back().columns;
    }

private:
    struct ChunkColumns {
        std::uint16_t chunk;
        SolverColumns columns;
    };

    const dna3::Fragment* fragment_;
    pma::Vector<ChunkColumns> read_;
};

// What the solvers state that RDF's solver record has no place for: each
// fact tallied over the solvers stating it otherwise than an RDF import
// leaves it - Invalid, 0, no deltas.
struct UnheldSolverFacts {
    impl::DroppedIndices normalizeMethods;
    impl::DroppedIndices automaticRadiusModes;
    impl::DroppedIndices axes;
    impl::DroppedIndices radii;
    impl::DroppedIndices weightThresholds;
    impl::DroppedIndices driverValues;

    // The solver at `slot` of `columns`, RDF's solver `index`.
    void tally(const SolverColumns& columns, n2io::LengthType slot, std::uint16_t index) {
        if (entryAt(columns.normalizeMethods, slot, dna3::RBFNormalizeMethod::Invalid) != dna3::RBFNormalizeMethod::Invalid) {
            normalizeMethods.add(index);
        }
        if (entryAt(columns.automaticRadiusModes, slot, dna3::AutomaticRadiusMode::Invalid) !=
            dna3::AutomaticRadiusMode::Invalid) {
            automaticRadiusModes.add(index);
        }
        if (entryAt(columns.axes, slot, dna3::TwistAxis::Invalid) != dna3::TwistAxis::Invalid) {
            axes.add(index);
        }
        if (entryAt(columns.radii, slot, 0.0f) != 0.0f) {
            radii.add(index);
        }
        if (entryAt(columns.weightThresholds, slot, 0.0f) != 0.0f) {
            weightThresholds.add(index);
        }
        if (entryAt(columns.deltas, slot, n2io::Buffer<const float>{}).length() != 0u) {
            driverValues.add(index);
        }
    }

    void record(Report& report) const {
        const char kind[] = "rbfSolver";
        reportUnheldFact(report,
                         Report::Code::RBFSolverNormalizeMethodUnheld,
                         kind,
                         normalizeMethods,
                         "a normalize method; RDF holds none, so it is dropped");
        reportUnheldFact(report,
                         Report::Code::RBFSolverAutomaticRadiusModeUnheld,
                         kind,
                         automaticRadiusModes,
                         "an automatic radius mode; RDF holds none, so it is dropped");
        reportUnheldFact(report, Report::Code::RBFSolverAxisUnheld, kind, axes, "a twist axis; RDF holds none, so it is dropped");
        reportUnheldFact(report,
                         Report::Code::RBFSolverRadiusUnheld,
                         kind,
                         radii,
                         "a radius other than 0; RDF holds none, so it is dropped");
        reportUnheldFact(report,
                         Report::Code::RBFSolverWeightThresholdUnheld,
                         kind,
                         weightThresholds,
                         "a weight threshold other than 0; RDF holds none, so it is dropped");
        reportUnheldFact(report,
                         Report::Code::RBFSolverDriverValuesUnheld,
                         kind,
                         driverValues,
                         "driver values; RDF holds none, so they are dropped");
    }
};

}  // namespace

void dna3RBFSolverToRDF(const dna3::Fragment& fragment,
                        rdf::RigDefinitionWriter& writer,
                        Report& report,
                        const pma::PolyAllocator<char>& alloc) {
    auto solverRefs = gatherChunkEntries(fragment, dna3::objects::RBFSolver, alloc);
    reorderChunkEntries(solverRefs, rbfSolverOrderOf(fragment, Format::RDF, alloc));
    const std::uint16_t numRBFSolvers = static_cast<std::uint16_t>(solverRefs.size());
    writer.clearRBFSolvers();
    if (numRBFSolvers == 0u)
        return;

    const auto jointToGlobal = pidToFormatIdx(jointOrderOf(fragment, Format::RDF, alloc), alloc);
    auto poseToGlobal = impl::makeHashed<impl::PidIndexMap>(alloc);
    {
        const auto poseRefs = rbfPoseRefsOf(fragment, alloc);
        for (std::size_t p = 0; p < poseRefs.size(); ++p) {
            const std::uint32_t index = static_cast<std::uint32_t>(p);
            poseToGlobal.emplace(poseRefs[p].pid, index);
        }
    }
    UnheldSolverFacts unheldFacts;
    SolverColumnsByChunk columnsByChunk{fragment, alloc};
    impl::sizeLegacyTable<std::uint16_t>(numRBFSolvers, [&](std::uint16_t last) { writer.setRBFSolverName(last, ""); });
    for (std::uint16_t g = 0; g < numRBFSolvers; ++g) {
        const auto& ref = solverRefs[g];
        const SolverColumns& columns = columnsByChunk.of(ref.chunk);
        unheldFacts.tally(columns, ref.slot, g);
        const auto& types = columns.solverTypes;
        const auto& dms = columns.distanceMethods;
        const auto& fts = columns.functionTypes;
        const auto& rowJointsCol = columns.jointIds;
        const auto& rowAttributesCol = columns.attributes;
        const auto& poses = columns.rbfPoseIds;
        const auto nm = entryAt(columns.names, ref.slot, n2io::Buffer<const char>{});
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto s = impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        writer.setRBFSolverName(g, s.c_str());
        if (ref.slot < types.length())
            writer.setRBFSolverType(g, rbfSolverTypeToRDF(types[ref.slot]));
        if (ref.slot < dms.length())
            writer.setRBFSolverDistanceMethod(g, rbfDistanceMethodToRDF(dms[ref.slot]));
        if (ref.slot < fts.length())
            writer.setRBFSolverFunctionType(g, rbfFunctionTypeToRDF(fts[ref.slot]));
        {
            // RDF inputs are (joint, category) pairs: the distinct (joint,
            // family) pairs of the driver rows in first-row order, a partial
            // family counting as its category (RDF has no partial notion);
            // a rotation input's representation is its first row's family,
            // the others Vector. Rows whose joint does not resolve are
            // skipped in all three arrays, keeping them parallel.
            const auto rowJoints = entryAt(rowJointsCol, ref.slot, n2io::Buffer<const n2io::PersistentId>{});
            const auto rowAttributes = entryAt(rowAttributesCol, ref.slot, n2io::Buffer<const dna3::JointAttribute>{});
            const n2io::LengthType numRows = std::min(rowJoints.length(), rowAttributes.length());
            auto inputs = impl::makeVec<std::uint16_t>(alloc);
            auto attrs = impl::makeVec<rdf::JointAttributeType>(alloc);
            auto repsOut = impl::makeVec<rdf::JointAttributeRepresentation>(alloc);
            auto seenJoints = impl::makeVec<n2io::PersistentId>(alloc);
            auto seenCategories = impl::makeVec<rdf::JointAttributeType>(alloc);
            std::uint32_t unresolved = 0;
            for (n2io::LengthType r = 0; r < numRows; ++r) {
                const auto category = jointAttributeTypeOf(rowAttributes[r]);
                if (category == rdf::JointAttributeType::Unspecified) {
                    continue;
                }
                bool seen = false;
                for (std::size_t k = 0; k < seenJoints.size() && !seen; ++k) {
                    seen = seenJoints[k] == rowJoints[r] && seenCategories[k] == category;
                }
                if (seen) {
                    continue;
                }
                seenJoints.push_back(rowJoints[r]);
                seenCategories.push_back(category);
                const auto it = jointToGlobal.find(rowJoints[r]);
                if (it == jointToGlobal.end()) {
                    ++unresolved;
                    continue;
                }
                inputs.push_back(it->second);
                attrs.push_back(category);
                if (category == rdf::JointAttributeType::Rotation) {
                    repsOut.push_back(rotationRepresentationToRDF(rowAttributes[r]));
                } else {
                    repsOut.push_back(rdf::JointAttributeRepresentation::Vector);
                }
            }
            writer.setRBFSolverInputJointIndices(g, inputs.data(), static_cast<std::uint16_t>(inputs.size()));
            writer.setRBFSolverInputJointAttributes(g, attrs.data(), static_cast<std::uint16_t>(attrs.size()));
            writer.setRBFSolverInputJointAttributeRepresentations(g, repsOut.data(), static_cast<std::uint16_t>(repsOut.size()));
            reportUnresolvedJoints(report, "rbfSolver", g, unresolved);
        }
        {
            const auto row = entryAt(poses, ref.slot, n2io::Buffer<const n2io::PersistentId>{});
            auto arr = impl::makeVec<std::uint16_t>(alloc);
            N2IO_IGNORE_USELESS_CAST_PUSH
            arr.reserve(static_cast<std::size_t>(row.length()));
            N2IO_IGNORE_USELESS_CAST_POP
            std::uint32_t unheld = 0;
            for (std::uint32_t k = 0; k < row.length(); ++k) {
                const auto it = poseToGlobal.find(row[k]);
                if (it != poseToGlobal.end()) {
                    arr.push_back(static_cast<std::uint16_t>(it->second));
                } else {
                    ++unheld;
                }
            }
            writer.setRBFSolverOutputPoseIndices(g, arr.data(), static_cast<std::uint16_t>(arr.size()));
            reportUnheldReferences(report, "rbfSolver", g, "", "RBF pose", unheld);
        }
    }
    unheldFacts.record(report);
}

static const char* const kDeclaredShaderName = "shader0";

void dna3TextureMapTypeToRDF(const dna3::Fragment& fragment,
                             rdf::RigDefinitionWriter& writer,
                             const pma::PolyAllocator<char>& alloc) {
    const auto names = fragment.textureMapTypes().names();
    const std::uint16_t length = static_cast<std::uint16_t>(names.length());
    writer.clearTextureMapTypes();
    impl::sizeLegacyTable<std::uint16_t>(length, [&](std::uint16_t last) { writer.setTextureMapTypeName(last, ""); });
    for (std::uint16_t g = 0; g < length; ++g) {
        const auto nm = names[g];
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto s = impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        writer.setTextureMapTypeName(g, s.c_str());
    }
}

void dna3TextureMapToRDF(const dna3::Fragment& fragment,
                         rdf::RigDefinitionWriter& writer,
                         Report& report,
                         const pma::PolyAllocator<char>& alloc) {
    const auto v = fragment.textureMaps();
    const auto names = v.names();
    const std::uint16_t length = static_cast<std::uint16_t>(names.length());
    writer.clearTextureMaps();
    if (length == 0u)
        return;
    const auto tmtPidToIdx = buildSingletonPidToIdx([&]() { return fragment.textureMapTypes(); }, alloc);
    const auto textureMapTypeIds = v.textureMapTypeIds();
    const auto isBase = v.isBaseFlags();
    impl::sizeLegacyTable<std::uint16_t>(length, [&](std::uint16_t last) { writer.setTextureMapName(last, ""); });
    for (std::uint16_t g = 0; g < length; ++g) {
        const auto nm = names[g];
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto s = impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        writer.setTextureMapName(g, s.c_str());
        if (g < textureMapTypeIds.length()) {
            const auto it = tmtPidToIdx.find(textureMapTypeIds[g]);
            if (lostReference(it != tmtPidToIdx.end(), textureMapTypeIds[g], !tmtPidToIdx.empty())) {
                char note[320];
                std::snprintf(note,
                              sizeof(note),
                              "textureMap %u \"%.*s\" type: names no texture map type RDF holds; written as 0",
                              g,
                              impl::printedLength<128>(s.size()),
                              s.c_str());
                addNote(report, Report::Code::ReferenceNamesNoRDFObject, note);
            }
            writer.setTextureMapTypeIndex(g, static_cast<std::uint16_t>(it != tmtPidToIdx.end() ? it->second : 0u));
        }
        writer.setTextureMapBase(g, g < isBase.length() && isBase[g] != 0u);
    }
}

void dna3TextureMaskToRDF(const dna3::Fragment& fragment,
                          rdf::RigDefinitionWriter& writer,
                          const pma::PolyAllocator<char>& alloc) {
    const auto names = fragment.textureMasks().names();
    const std::uint16_t length = static_cast<std::uint16_t>(names.length());
    writer.clearTextureMasks();
    impl::sizeLegacyTable<std::uint16_t>(length, [&](std::uint16_t last) { writer.setTextureMaskName(last, ""); });
    for (std::uint16_t g = 0; g < length; ++g) {
        const auto nm = names[g];
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto s = impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        writer.setTextureMaskName(g, s.c_str());
    }
}

void dna3ShaderToRDF(const dna3::Fragment& fragment,
                     rdf::RigDefinitionWriter& writer,
                     Report& report,
                     const pma::PolyAllocator<char>& alloc) {
    const auto sh = fragment.shaders();
    const auto ids = sh.ids();
    const std::uint16_t length = static_cast<std::uint16_t>(ids.length());
    writer.clearShaders();
    if (length == 0u) {
        const auto meshes = buildRDFMeshDomainOrder(fragment, alloc).size();
        if (meshes == 0u)
            return;
        writer.setShaderName(0u, kDeclaredShaderName);
        writer.setShaderType(0u, rdf::ShaderType::Unspecified);
        char note[160];
        std::snprintf(note,
                      sizeof(note),
                      "shaders: the fragment holds none and RDF reads one per mesh; %u meshes shaded by the declared \"%s\" of "
                      "Unspecified type",
                      static_cast<unsigned>(meshes),
                      kDeclaredShaderName);
        addNote(report, Report::Code::ShadersAbsent, note);
        return;
    }
    const auto tmtPidToIdx = buildSingletonPidToIdx([&]() { return fragment.textureMapTypes(); }, alloc);
    const auto uvSetSlot = buildSingletonPidToIdx([&]() { return fragment.uvSets(); }, alloc);
    const auto uvSetNames = fragment.uvSets().names();

    const auto names = sh.names();
    const auto types = sh.types();
    const auto inputs = sh.inputs();
    const auto parameters = sh.parameters();

    struct InputEntry {
        impl::String name;
        std::uint16_t typeIdx;
    };
    struct ParamEntry {
        impl::String name;
        float value;
    };
    auto inputPool = impl::makeVec<InputEntry>(alloc);
    auto paramPool = impl::makeVec<ParamEntry>(alloc);
    auto inputKeyToIdx = impl::makeHashed<impl::Map<impl::String, std::uint16_t, impl::StringHash>>(alloc);
    auto paramKeyToIdx = impl::makeHashed<impl::Map<impl::String, std::uint16_t, impl::StringHash>>(alloc);

    impl::sizeLegacyTable<std::uint16_t>(length, [&](std::uint16_t last) { writer.setShaderName(last, ""); });
    for (std::uint16_t g = 0; g < length; ++g) {
        const auto nm = entryAt(names, g, n2io::Buffer<const char>{});
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto s = impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        writer.setShaderName(g, s.c_str());
        writer.setShaderType(g, shaderTypeToRDF(entryAt(types, g, dna3::ShaderType{})));

        // Inputs.
        auto inIndices = impl::makeVec<std::uint16_t>(alloc);
        const auto inRow = entryAt(inputs, g, n2io::Buffer<n2io::Proxy<const dna3::ShaderInput>>{});
        N2IO_IGNORE_USELESS_CAST_PUSH
        inIndices.reserve(static_cast<std::size_t>(inRow.length()));
        N2IO_IGNORE_USELESS_CAST_POP
        for (std::uint32_t i = 0; i < inRow.length(); ++i) {
            const auto row = inRow[i];
            const auto rn = row.name();
            N2IO_IGNORE_USELESS_CAST_PUSH
            const auto iname = impl::makeString(rn.data(), static_cast<std::size_t>(rn.length()), alloc);
            N2IO_IGNORE_USELESS_CAST_POP
            const auto tit = tmtPidToIdx.find(row.textureMapTypeId());
            if (lostReference(tit != tmtPidToIdx.end(), row.textureMapTypeId(), !tmtPidToIdx.empty())) {
                char note[320];
                std::snprintf(note,
                              sizeof(note),
                              "shader \"%.*s\" input \"%.*s\" type: names no texture map type RDF holds; written as 0",
                              impl::printedLength<96>(s.size()),
                              s.c_str(),
                              impl::printedLength<96>(iname.size()),
                              iname.c_str());
                addNote(report, Report::Code::ReferenceNamesNoRDFObject, note);
            }
            const auto typeIdx = static_cast<std::uint16_t>(tit != tmtPidToIdx.end() ? tit->second : 0u);
            // An input sampling a set other than "uv0" (the one the legacy
            // formats imply) loses that choice; "uv0" and no set are RDF's own.
            // An id naming no UVSet is reported as such, never as a set with
            // an empty name; the validator owns that verdict.
            const auto uvSetId = row.uvSetId();
            if (!(uvSetId == n2io::PersistentId{})) {
                const auto sit = uvSetSlot.find(uvSetId);
                const bool named = sit != uvSetSlot.end() && sit->second < uvSetNames.length();
                const auto setName = named ? uvSetNames[sit->second] : n2io::Buffer<const char>{};
                if (!named) {
                    char note[320];
                    std::snprintf(note,
                                  sizeof(note),
                                  "shader \"%.*s\" input \"%.*s\": samples a UV set id naming no UVSet; RDF has no UV-set "
                                  "notion, so the reference is dropped",
                                  impl::printedLength<96>(s.size()),
                                  s.c_str(),
                                  impl::printedLength<96>(iname.size()),
                                  iname.c_str());
                    addNote(report, Report::Code::ShaderInputNamesNoUVSet, note);
                } else if (!isRestoredUVSetName(setName)) {
                    char note[400];
                    std::snprintf(note,
                                  sizeof(note),
                                  "shader \"%.*s\" input \"%.*s\": samples UV set \"%.*s\"; RDF has no UV-set notion, so the "
                                  "set is dropped",
                                  impl::printedLength<96>(s.size()),
                                  s.c_str(),
                                  impl::printedLength<96>(iname.size()),
                                  iname.c_str(),
                                  impl::printedLength<96>(setName.length()),
                                  setName.data() != nullptr ? setName.data() : "");
                    addNote(report, Report::Code::ShaderInputUVSetUnheld, note);
                }
            }
            impl::String key = iname;
            key.push_back('\0');
            key.append(reinterpret_cast<const char*>(&typeIdx), sizeof(typeIdx));
            auto kit = inputKeyToIdx.find(key);
            std::uint16_t poolIdx;
            if (kit == inputKeyToIdx.end()) {
                poolIdx = static_cast<std::uint16_t>(inputPool.size());
                inputPool.push_back({iname, typeIdx});
                inputKeyToIdx.emplace(key, poolIdx);
            } else {
                poolIdx = kit->second;
            }
            inIndices.push_back(poolIdx);
        }
        writer.setShaderInputIndices(g, inIndices.data(), static_cast<std::uint16_t>(inIndices.size()));

        // Parameters.
        auto pIndices = impl::makeVec<std::uint16_t>(alloc);
        const auto pRow = entryAt(parameters, g, n2io::Buffer<n2io::Proxy<const dna3::ShaderParameter>>{});
        N2IO_IGNORE_USELESS_CAST_PUSH
        pIndices.reserve(static_cast<std::size_t>(pRow.length()));
        N2IO_IGNORE_USELESS_CAST_POP
        for (std::uint32_t i = 0; i < pRow.length(); ++i) {
            const auto row = pRow[i];
            const auto rn = row.name();
            N2IO_IGNORE_USELESS_CAST_PUSH
            const auto pname = impl::makeString(rn.data(), static_cast<std::size_t>(rn.length()), alloc);
            N2IO_IGNORE_USELESS_CAST_POP
            const float value = row.value();
            impl::String key = pname;
            key.push_back('\0');
            key.append(reinterpret_cast<const char*>(&value), sizeof(value));
            auto kit = paramKeyToIdx.find(key);
            std::uint16_t poolIdx;
            if (kit == paramKeyToIdx.end()) {
                poolIdx = static_cast<std::uint16_t>(paramPool.size());
                paramPool.push_back({pname, value});
                paramKeyToIdx.emplace(key, poolIdx);
            } else {
                poolIdx = kit->second;
            }
            pIndices.push_back(poolIdx);
        }
        writer.setShaderParameterIndices(g, pIndices.data(), static_cast<std::uint16_t>(pIndices.size()));
    }

    // Emit the deduped global pools.
    impl::sizeLegacyTable<std::uint16_t>(inputPool.size(), [&](std::uint16_t last) { writer.setShaderInputName(last, ""); });
    impl::sizeLegacyTable<std::uint16_t>(paramPool.size(), [&](std::uint16_t last) { writer.setShaderParameterName(last, ""); });
    for (std::size_t i = 0; i < inputPool.size(); ++i) {
        writer.setShaderInputName(static_cast<std::uint16_t>(i), inputPool[i].name.c_str());
        writer.setShaderInputTextureMapTypeIndex(static_cast<std::uint16_t>(i), inputPool[i].typeIdx);
    }
    for (std::size_t i = 0; i < paramPool.size(); ++i) {
        writer.setShaderParameterName(static_cast<std::uint16_t>(i), paramPool[i].name.c_str());
        writer.setShaderParameterValue(static_cast<std::uint16_t>(i), paramPool[i].value);
    }
}

void dna3MeshShaderToRDF(const dna3::Fragment& fragment,
                         rdf::RigDefinitionWriter& writer,
                         Report& report,
                         const pma::PolyAllocator<char>& alloc) {
    const auto meshPidToIdx = buildRDFMeshPidToGlobal(fragment, alloc);
    const auto shaderPidToIdx = buildSingletonPidToIdx([&]() { return fragment.shaders(); }, alloc);
    const std::uint32_t chunkSpan = fragment.unitIdSpan();
    for (std::uint32_t chunk = 0; chunk < chunkSpan; ++chunk) {
        const auto rows = fragment.meshShaderAssignments(chunk).assignments();
        for (std::uint32_t r = 0; r < rows.length(); ++r) {
            const auto row = rows[r];
            const auto mIt = meshPidToIdx.find(row.meshId);
            if (mIt == meshPidToIdx.end())
                continue;
            const auto sIt = shaderPidToIdx.find(row.shaderId);
            if (lostReference(sIt != shaderPidToIdx.end(), row.shaderId, !shaderPidToIdx.empty())) {
                char note[160];
                std::snprintf(note, sizeof(note), "mesh %u shader: names no shader RDF holds; written as 0", mIt->second);
                addNote(report, Report::Code::ReferenceNamesNoRDFObject, note);
            }
            writer.setMeshShaderIndex(static_cast<std::uint16_t>(mIt->second),
                                      static_cast<std::uint16_t>(sIt != shaderPidToIdx.end() ? sIt->second : 0u));
        }
    }
}

namespace {

// RDF's validation takes a mirror only of the entry mirroring it back, and a
// Left or Right side only on an entry of such a pair: an entry mirroring
// another that does not mirror it back, or one at or past the table's
// length, and a Left or Right entry mirroring itself, are stated their own
// mirror, a Left or Right side NoSymmetry, and handed to `restated` with
// the mirror they stated. A pair stating another side is written as held,
// and so is a Left or Right entry mirroring itself where
// `selfMirrorSidesHeld`: a mesh states each vertex of a one-sided mesh so,
// its twin being another mesh. `sides` is parallel to `mappings`.
template<class TIndex, class TRestated>
void keepReciprocalMirrors(pma::Vector<TIndex>& mappings,
                           pma::Vector<rdf::SymmetrySide>& sides,
                           bool selfMirrorSidesHeld,
                           TRestated restated) {
    for (std::size_t g = 0; g < mappings.size(); ++g) {
        const TIndex stated = mappings[g];
        if (stated != g && stated < mappings.size() && mappings[stated] == g) {
            continue;
        }
        const bool sided = sides[g] == rdf::SymmetrySide::Left || sides[g] == rdf::SymmetrySide::Right;
        if (stated == g && (!sided || selfMirrorSidesHeld)) {
            continue;
        }
        mappings[g] = static_cast<TIndex>(g);
        if (sided) {
            sides[g] = rdf::SymmetrySide::NoSymmetry;
        }
        restated(g, stated, sided);
    }
}

}  // namespace

void dna3MeshSymmetryToRDF(const dna3::Fragment& fragment,
                           rdf::RigDefinitionWriter& writer,
                           Report& report,
                           const pma::PolyAllocator<char>& alloc) {
    writer.clearSymmetryMeshes();
    const auto meshPidToGlobal = buildRDFMeshPidToGlobal(fragment, alloc);
    auto stored = impl::makeVec<LODDomainEntry>(alloc);
    const std::uint32_t chunkSpan = chunkSpanOf(fragment);
    for (std::uint32_t chunk = 0; chunk < chunkSpan; ++chunk) {
        const auto rows = fragment.meshSymmetries(chunk).symmetries();
        for (std::uint32_t r = 0; r < rows.length(); ++r) {
            stored.push_back({rows[r].meshId(), static_cast<std::uint16_t>(chunk), r});
        }
    }
    const auto records = inRecordOrder(stored, readFormatOrder(fragment, Format::RDF, objects::RDFSymmetryMesh, alloc), alloc);
    impl::sizeLegacyTable<std::uint16_t>(records.size(), [&](std::uint16_t last) { writer.setSymmetryMeshMeshIndex(last, 0u); });
    for (std::size_t at = 0; at < records.size(); ++at) {
        const auto g = static_cast<std::uint16_t>(at);
        const auto row = fragment.meshSymmetries(records[at].chunk).symmetries()[records[at].slot];
        const auto it = meshPidToGlobal.find(row.meshId());
        if (lostReference(it != meshPidToGlobal.end(), row.meshId(), !meshPidToGlobal.empty())) {
            char note[160];
            std::snprintf(note, sizeof(note), "symmetryMesh %u mesh: names no mesh RDF exports; written as 0", g);
            addNote(report, Report::Code::ReferenceNamesNoRDFObject, note);
        }
        writer.setSymmetryMeshMeshIndex(g, static_cast<std::uint16_t>(it != meshPidToGlobal.end() ? it->second : 0u));
        const auto vp = row.vertexPairings();
        const auto vs = row.vertexSides();
        N2IO_IGNORE_USELESS_CAST_PUSH
        pma::Vector<std::uint32_t> pairings(static_cast<std::size_t>(vp.length()), std::uint32_t{}, alloc);
        pma::Vector<rdf::SymmetrySide> sides(static_cast<std::size_t>(vs.length()), rdf::SymmetrySide{}, alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        for (std::uint32_t k = 0; k < vp.length(); ++k)
            pairings[k] = vp[k];
        for (std::uint32_t k = 0; k < vs.length(); ++k)
            sides[k] = symmetrySideToRDF(vs[k]);
        // Sides of another length than the pairings - none stated among them
        // - are a record RDF refuses whatever it pairs: written as held.
        std::uint32_t restated = 0u;
        std::size_t first = 0u;
        if (sides.size() == pairings.size()) {
            keepReciprocalMirrors(pairings,
                                  sides,
                                  true,
                                  [&restated, &first](std::size_t v, std::uint32_t /*stated*/, bool /*sided*/) {
                                      if (restated++ == 0u) {
                                          first = v;
                                      }
                                  });
        }
        if (restated != 0u) {
            char note[200];
            std::snprintf(note,
                          sizeof(note),
                          "symmetryMesh %u: %u vertices pairing with a vertex not pairing them back or past the "
                          "pairings, the first %u; stated their own pair",
                          static_cast<unsigned>(g),
                          restated,
                          static_cast<unsigned>(first));
            addNote(report, Report::Code::VertexMirrorNotReciprocal, note);
        }
        writer.setSymmetryMeshVertexMappings(g, pairings.data(), static_cast<std::uint32_t>(pairings.size()));
        writer.setSymmetryMeshVertexSides(g, sides.data(), static_cast<std::uint32_t>(sides.size()));
    }
}

void dna3JointSymmetryToRDF(const dna3::Fragment& fragment,
                            rdf::RigDefinitionWriter& writer,
                            Report& report,
                            const pma::PolyAllocator<char>& alloc) {
    const auto order = jointOrderOf(fragment, Format::RDF, alloc);
    const auto jointPidToGlobal = pidToFormatIdx(order, alloc);
    const std::uint16_t total = static_cast<std::uint16_t>(order.size());
    if (total == 0u)
        return;

    pma::Vector<std::uint16_t> mappings(order.size(), std::uint16_t{}, alloc);
    pma::Vector<rdf::SymmetrySide> sides(order.size(), rdf::SymmetrySide::NoSymmetry, alloc);
    for (std::size_t g = 0; g < order.size(); ++g)
        mappings[g] = static_cast<std::uint16_t>(g);
    impl::OrderSlotWalk walk{jointPidToGlobal, order.size(), alloc};
    walk.forEachHeld([&fragment](std::uint32_t L) { return fragment.joints(L); },
                     ChunkLODs{fragment, dna3::units::jointIdTable, alloc},
                     [&](const dna3::Joints<dna3::ReadOnly>& /*joints*/, std::uint32_t L) {
                         const auto js = fragment.jointSymmetries(L);
                         const auto mirror = js.mirrorJointIds();
                         const auto sd = js.sides();
                         return [&jointPidToGlobal, &mappings, &sides, mirror, sd, total](std::uint32_t i, std::uint16_t g) {
                             if (i >= mirror.length()) {
                                 return;
                             }
                             // A null mirror states none, as the joint's own
                             // does; any other outside the order is stated
                             // past its last slot.
                             const auto mit = jointPidToGlobal.find(mirror[i]);
                             if (mit != jointPidToGlobal.end()) {
                                 mappings[g] = mit->second;
                             } else if (!(mirror[i] == n2io::PersistentId{})) {
                                 mappings[g] = total;
                             }
                             if (i < sd.length()) {
                                 sides[g] = symmetrySideToRDF(sd[i]);
                             }
                         };
                     });
    keepReciprocalMirrors(mappings, sides, false, [&report, total](std::size_t g, std::uint16_t stated, bool sided) {
        char note[160];
        if (stated == g) {
            std::snprintf(note,
                          sizeof(note),
                          "joint %u: a Left or Right side mirroring no other RDF joint; stated NoSymmetry",
                          static_cast<unsigned>(g));
            addNote(report, Report::Code::JointSideWithoutMirror, note);
            return;
        }
        if (stated >= total) {
            std::snprintf(note,
                          sizeof(note),
                          "joint %u: mirrors no joint of RDF's joint order; stated its own mirror%s",
                          static_cast<unsigned>(g),
                          sided ? ", NoSymmetry" : "");
        } else {
            std::snprintf(note,
                          sizeof(note),
                          "joint %u: mirrors joint %u, which does not mirror it; stated its own mirror%s",
                          static_cast<unsigned>(g),
                          static_cast<unsigned>(stated),
                          sided ? ", NoSymmetry" : "");
        }
        addNote(report, Report::Code::JointMirrorNotReciprocal, note);
    });
    writer.setSymmetryJointMappings(mappings.data(), total);
    writer.setSymmetryJointSides(sides.data(), total);
}

void dna3SkinTransferToRDF(const dna3::Fragment& fragment,
                           rdf::RigDefinitionWriter& writer,
                           Report& report,
                           const pma::PolyAllocator<char>& alloc) {
    writer.clearSkinTransfers();
    const auto meshPidToGlobal = buildRDFMeshPidToGlobal(fragment, alloc);
    const auto jointPidToGlobal = pidToFormatIdx(jointOrderOf(fragment, Format::RDF, alloc), alloc);
    auto unresolved = [&report](std::uint16_t g, const char* site, const char* kind) {
        char note[160];
        std::snprintf(note, sizeof(note), "skinTransfer %u %s: names no %s RDF exports; written as 0", g, site, kind);
        addNote(report, Report::Code::ReferenceNamesNoRDFObject, note);
    };
    auto mesh = [&](std::uint16_t g, const char* site, const n2io::PersistentId& p) {
        const auto it = meshPidToGlobal.find(p);
        if (lostReference(it != meshPidToGlobal.end(), p, !meshPidToGlobal.empty())) {
            unresolved(g, site, "mesh");
        }
        return static_cast<std::uint16_t>(it != meshPidToGlobal.end() ? it->second : 0u);
    };
    auto joint = [&](std::uint16_t g, const char* site, const n2io::PersistentId& p) {
        const auto it = jointPidToGlobal.find(p);
        if (lostReference(it != jointPidToGlobal.end(), p, !jointPidToGlobal.empty())) {
            unresolved(g, site, "joint");
        }
        return it != jointPidToGlobal.end() ? it->second : std::uint16_t{0};
    };
    auto stored = impl::makeVec<LODDomainEntry>(alloc);
    const std::uint32_t chunkSpan = chunkSpanOf(fragment);
    for (std::uint32_t chunk = 0; chunk < chunkSpan; ++chunk) {
        const auto rows = fragment.skinTransfers(chunk).transfers();
        for (std::uint32_t r = 0; r < rows.length(); ++r) {
            stored.push_back({rows[r].meshId(), static_cast<std::uint16_t>(chunk), r});
        }
    }
    const auto records = inRecordOrder(stored, readFormatOrder(fragment, Format::RDF, objects::RDFSkinTransfer, alloc), alloc);
    impl::sizeLegacyTable<std::uint16_t>(records.size(),
                                         [&](std::uint16_t last) { writer.setSkinTransferGeometryMeshIndex(last, 0u); });
    for (std::size_t at = 0; at < records.size(); ++at) {
        const auto g = static_cast<std::uint16_t>(at);
        const auto row = fragment.skinTransfers(records[at].chunk).transfers()[records[at].slot];
        writer.setSkinTransferGeometryMeshIndex(g, mesh(g, "geometry mesh", row.meshId()));
        writer.setSkinTransferTargetMeshIndex(g, mesh(g, "target mesh", row.targetMeshId()));
        writer.setSkinTransferSourceMeshIndex(g, mesh(g, "source mesh", row.sourceMeshId()));
        const auto mappings = row.mappings();
        char site[64];
        N2IO_IGNORE_USELESS_CAST_PUSH
        const std::size_t numMappings = static_cast<std::size_t>(mappings.length());
        N2IO_IGNORE_USELESS_CAST_POP
        impl::sizeLegacyTable<std::uint16_t>(numMappings,
                                             [&](std::uint16_t last) { writer.setSkinTransferTargetJointIndex(g, last, 0u); });
        for (std::uint32_t m = 0; m < numMappings; ++m) {
            const auto mp = mappings[m];
            std::snprintf(site, sizeof(site), "mapping %u target joint", m);
            writer.setSkinTransferTargetJointIndex(g, static_cast<std::uint16_t>(m), joint(g, site, mp.targetJointId()));
            const auto sj = mp.sourceJointIds();
            N2IO_IGNORE_USELESS_CAST_PUSH
            pma::Vector<std::uint16_t> arr(static_cast<std::size_t>(sj.length()), std::uint16_t{}, alloc);
            N2IO_IGNORE_USELESS_CAST_POP
            for (std::uint32_t k = 0; k < sj.length(); ++k) {
                std::snprintf(site, sizeof(site), "mapping %u source joint %u", m, k);
                arr[k] = joint(g, site, sj[k]);
            }
            writer.setSkinTransferSourceJointIndices(g,
                                                     static_cast<std::uint16_t>(m),
                                                     arr.data(),
                                                     static_cast<std::uint16_t>(arr.size()));
        }
    }
}

void dna3MixRegionToRDF(const dna3::Fragment& fragment,
                        rdf::RigDefinitionWriter& writer,
                        Report& report,
                        const pma::PolyAllocator<char>& alloc) {
    const auto mr = fragment.mixRegions(0);
    const auto names = mr.names();
    const n2io::LengthType length = mr.ids().length();
    writer.clearMixRegions();
    if (length == 0u)
        return;

    // RDF holds a single partitioning: emit the set RDF recorded as its own
    // (a merge keeps the other importer's sets too), else the first-authored
    // (lowest ordinal) set; regions of any further set have no RDF
    // representation and are dropped. A fragment holding no set leaves
    // `firstSet` the null id: the regions naming no set are RDF's.
    const auto sets = fragment.mixRegionSets();
    const auto setPids = sets.ids();
    const auto setNames = sets.names();
    n2io::PersistentId firstSet;
    bool haveFirst = false;
    {
        const auto recorded = readFormatOrder(fragment, Format::RDF, dna3::objects::MixRegionSet, alloc);
        for (std::size_t r = 0; r < recorded.size() && !haveFirst; ++r) {
            for (std::uint32_t i = 0; i < setPids.length() && !haveFirst; ++i) {
                if (setPids[i] == recorded[r]) {
                    firstSet = recorded[r];
                    haveFirst = true;
                }
            }
        }
    }
    if (!haveFirst) {
        for (std::uint32_t i = 0; i < setPids.length(); ++i) {
            if (!haveFirst || setPids[i].ordinal() < firstSet.ordinal()) {
                firstSet = setPids[i];
                haveFirst = true;
            }
        }
    }
    const auto mixRegionSetIds = mr.mixRegionSetIds();
    const auto setOf = [&mixRegionSetIds](n2io::LengthType g) -> n2io::PersistentId {
        return entryAt(mixRegionSetIds, g, n2io::PersistentId{});
    };
    for (std::uint32_t i = 0; i < setPids.length(); ++i) {
        if (setPids[i] == firstSet)
            continue;
        std::uint32_t dropped = 0;
        for (n2io::LengthType g = 0; g < length; ++g) {
            if (setOf(g) == setPids[i])
                ++dropped;
        }
        const auto nm = entryAt(setNames, i, n2io::Buffer<const char>{});
        char note[256];
        std::snprintf(note,
                      sizeof(note),
                      "mixRegionSet \"%.*s\": RDF holds one region-affiliation set, so it is dropped with its %u regions",
                      impl::printedLength<128>(nm.length()),
                      nm.data() != nullptr ? nm.data() : "",
                      dropped);
        addNote(report, Report::Code::MixRegionSetsBeyondOne, note);
    }

    const auto jointPidToGlobal = pidToFormatIdx(jointOrderOf(fragment, Format::RDF, alloc), alloc);
    const auto splitMapPidToGlobal = buildSingletonPidToIdx([&]() { return fragment.splitMaps(); }, alloc);
    const auto jointIds = mr.jointIds();
    const auto jointWeights = mr.jointWeights();
    const auto splitMapIds = mr.splitMapIds();
    // The slots of the regions RDF's set holds, RDF's regions in that order.
    auto slots = impl::makeVec<n2io::LengthType>(alloc);
    for (n2io::LengthType g = 0; g < length; ++g) {
        const n2io::PersistentId setId = setOf(g);
        if (setId != firstSet) {
            // A region of a listed further set was recorded with its set; one
            // naming no set the fragment holds (null beside a set, or
            // dangling) is recorded by itself.
            bool listed = false;
            for (std::uint32_t i = 0; i < setPids.length() && !listed; ++i)
                listed = setPids[i] == setId;
            if (!listed) {
                const auto nm = entryAt(names, g, n2io::Buffer<const char>{});
                char note[224];
                std::snprintf(note,
                              sizeof(note),
                              "mixRegion \"%.*s\": names no region-affiliation set, so RDF drops it",
                              impl::printedLength<128>(nm.length()),
                              nm.data() != nullptr ? nm.data() : "");
                addNote(report, Report::Code::MixRegionNamesNoSet, note);
            }
            continue;
        }
        slots.push_back(g);
    }
    capHeldSlots(slots, "mixRegion", report);
    impl::sizeLegacyTable<std::uint16_t>(slots.size(), [&](std::uint16_t last) { writer.setMixRegionName(last, ""); });
    for (std::size_t written = 0; written < slots.size(); ++written) {
        const n2io::LengthType g = slots[written];
        const std::uint16_t out = static_cast<std::uint16_t>(written);
        const auto nm = entryAt(names, g, n2io::Buffer<const char>{});
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto s = impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        writer.setMixRegionName(out, s.c_str());
        {
            // RDF pairs weight k with joint index k: a weight leaves with the
            // joint it weighs, and of a malformed fragment's two rows sized
            // apart the common prefix is exported, recorded.
            const auto row = entryAt(jointIds, g, n2io::Buffer<const n2io::PersistentId>{});
            const auto weightRow = entryAt(jointWeights, g, n2io::Buffer<const float>{});
            if (row.length() != weightRow.length()) {
                char note[192];
                std::snprintf(note,
                              sizeof(note),
                              "mixRegion %u: malformed fragment - jointIds (%llu) and jointWeights (%llu) sized apart; "
                              "exporting the common prefix",
                              static_cast<unsigned>(out),
                              static_cast<unsigned long long>(row.length()),
                              static_cast<unsigned long long>(weightRow.length()));
                addNote(report, Report::Code::ParallelColumnsSizedApart, note);
            }
            const auto paired = std::min(row.length(), weightRow.length());
            auto indices = impl::makeVec<std::uint16_t>(alloc);
            auto weights = impl::makeVec<float>(alloc);
            N2IO_IGNORE_USELESS_CAST_PUSH
            indices.reserve(static_cast<std::size_t>(paired));
            weights.reserve(static_cast<std::size_t>(paired));
            N2IO_IGNORE_USELESS_CAST_POP
            std::uint32_t unresolved = 0;
            for (n2io::LengthType k = 0; k < paired; ++k) {
                const auto it = jointPidToGlobal.find(row[k]);
                if (it == jointPidToGlobal.end()) {
                    ++unresolved;
                    continue;
                }
                indices.push_back(it->second);
                weights.push_back(weightRow[k]);
            }
            reportUnresolvedJoints(report, "mixRegion", out, unresolved);
            indices.resize(capReferences(report, "mixRegion", out, "", "joint", indices.size()));
            weights.resize(indices.size());
            writer.setMixRegionJointIndices(out, indices.data(), static_cast<std::uint16_t>(indices.size()));
            writer.setMixRegionJointWeights(out, weights.data(), static_cast<std::uint16_t>(weights.size()));
        }
        {
            const auto row = entryAt(splitMapIds, g, n2io::Buffer<const n2io::PersistentId>{});
            auto arr = impl::makeVec<std::uint16_t>(alloc);
            N2IO_IGNORE_USELESS_CAST_PUSH
            arr.reserve(static_cast<std::size_t>(row.length()));
            N2IO_IGNORE_USELESS_CAST_POP
            std::uint32_t droppedSplitMaps = 0;
            for (n2io::LengthType k = 0; k < row.length(); ++k) {
                const auto it = splitMapPidToGlobal.find(row[k]);
                if (it != splitMapPidToGlobal.end() && it->second < kIndexListSpan)
                    arr.push_back(static_cast<std::uint16_t>(it->second));
                else
                    ++droppedSplitMaps;
            }
            reportUnheldReferences(report, "mixRegion", out, "", "split map", droppedSplitMaps);
            arr.resize(capReferences(report, "mixRegion", out, "", "split map", arr.size()));
            writer.setMixRegionSplitMapIndices(out, arr.data(), static_cast<std::uint16_t>(arr.size()));
        }
    }
}

namespace {

// RDF stores a SplitJoint rotation as Euler angles only: an entry whose
// tags name anything but Euler components (Invalid reading as the slot's
// Euler default) - a quaternion record or a malformed tag - has no RDF
// expression and the export refuses rather than convert values.
static bool rdfSplitJointRotationGate(const dna3::Fragment& fragment) {
    const auto rotationAttributes = fragment.splitJoints().rotationAttributes();
    for (std::uint32_t g = 0; g < rotationAttributes.length(); ++g) {
        for (std::uint32_t slot = 0; slot < 4u; ++slot) {
            const auto tag = rotationAttributes[g][slot];
            if (tag != dna3::JointAttribute::Invalid && !inFamily(tag, dna3::JointAttribute::EulerX, 3u)) {
                std::fprintf(stderr,
                             "exportRDFStream: split joint %u carries rotation tag 0x%02X; RDF stores Euler "
                             "angles only\n",
                             g,
                             static_cast<unsigned>(tag));
                return false;
            }
        }
    }
    return true;
}

// An RDF rotation input has one representation: a joint whose solver rows
// span both rotation families has no RDF expression and the export refuses
// rather than keep the first row's family. A detached (null-joint) row
// names no joint and is exempt.
static bool rdfSolverRotationFamilyGate(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    const ChunkLODs chunks{fragment, dna3::units::rbfSolverIdTable, alloc};
    return chunks.visitChunks([&fragment](n2io::UnitId chunk) {
        const auto solvers = fragment.rbfSolvers(chunk);
        const auto names = solvers.names();
        const auto rowJointsCol = solvers.jointIds();
        const auto rowAttributesCol = solvers.attributes();
        const auto numEntries = std::min(rowJointsCol.length(), rowAttributesCol.length());
        for (n2io::LengthType s = 0; s < numEntries; ++s) {
            const auto rowJoints = rowJointsCol[s];
            const auto rowAttributes = rowAttributesCol[s];
            const auto numRows = std::min(rowJoints.length(), rowAttributes.length());
            for (n2io::LengthType r = 0; r < numRows; ++r) {
                if (rowJoints[r] == n2io::PersistentId{} || !inFamily(rowAttributes[r], dna3::JointAttribute::QuaternionX, 4u)) {
                    continue;
                }
                for (n2io::LengthType e = 0; e < numRows; ++e) {
                    if (rowJoints[e] == rowJoints[r] && inFamily(rowAttributes[e], dna3::JointAttribute::EulerX, 3u)) {
                        const auto name = entryAt(names, s, n2io::Buffer<const char>{});
                        std::fprintf(stderr,
                                     "exportRDFStream: RBF solver \"%.*s\" mixes Euler and quaternion "
                                     "rotation rows of one joint; RDF stores one representation per input\n",
                                     impl::printedLength<128>(name.length()),
                                     name.data() != nullptr ? name.data() : "");
                        return false;
                    }
                }
            }
        }
        return true;
    });
}

Payload dna3FragmentToRDFStream(const dna3::Fragment& fragment,
                                Report* callerReport,
                                const ExportConfig*,
                                pma::MemoryResource* memRes) {
    Report ownReport{memRes};
    Report& report = callerReport != nullptr ? *callerReport : ownReport;
    const pma::PolyAllocator<char> alloc{memRes};
    const char* unknownConvention = descriptorConventionUnknown(descriptorConventionsOf(fragment));
    if (unknownConvention != nullptr) {
        std::fprintf(stderr,
                     "exportRDFStream: the descriptor's %s names no value RDF can state; the export refuses\n",
                     unknownConvention);
        return {};
    }
    const std::uint16_t numLODs = resolveNumLODs(fragment);
    if (!rdfSplitJointRotationGate(fragment) || !rdfSolverRotationFamilyGate(fragment, alloc)) {
        return {};
    }
    auto stream = pma::makeScoped<trio::MemoryStream>(memRes);
    auto writer = pma::makeScoped<rdf::RigDefinitionBinaryStreamWriter>(stream.get(), memRes);
    const auto phaseExport = buildPhaseExport(fragment, report, alloc);
    if (phaseExport.numRecords > 0xFFFFu) {
        std::fprintf(stderr,
                     "exportRDFStream: the expressions and their phases take %u RDF expression records, more "
                     "than RDF's index names; the export refuses\n",
                     static_cast<unsigned>(phaseExport.numRecords));
        return {};
    }
    const auto partExport = buildPartExport(fragment, report, alloc);

    dna3DescriptorToRDF(fragment, *writer, alloc);
    if (!dna3JointToRDF(fragment, *writer, alloc) || !dna3ControlToRDF(fragment, *writer, report, alloc) ||
        !dna3LODToRDF(fragment, *writer, report, alloc)) {
        return {};
    }
    dna3MeshToRDF(fragment, *writer, report, alloc);
    // Partitions.
    dna3RegionToRDF(fragment, *writer, partExport, report, alloc);
    dna3JointGroupToRDF(fragment, *writer, partExport, report, alloc);
    // Splits.
    dna3SplitJointsToRDF(fragment, *writer, partExport);
    dna3SplitMapToRDF(fragment, *writer, report, alloc);
    // Behavior math: expression identity/functions first, then mesh deformations layer per-expression arrays on top.
    dna3ExpressionToRDF(fragment, *writer, phaseExport, partExport, report, alloc);
    if (!dna3AnimatedMapToRDF(fragment, *writer, phaseExport, report, alloc)) {
        return {};
    }
    dna3ExpressionRegionsToRDF(fragment, *writer, phaseExport, partExport, report, alloc);
    dna3ExpressionMeshDeformationToRDF(fragment, *writer, phaseExport, report, alloc);
    dna3PSDDefinitionToRDF(fragment, numLODs, *writer, phaseExport, alloc);
    dna3PSDNetToRDF(fragment, *writer, phaseExport, report, alloc);
    // Advanced solvers.
    dna3TwistToRDF(fragment, *writer, report, alloc);
    dna3SwingToRDF(fragment, *writer, report, alloc);
    dna3RBFPoseToRDF(fragment, *writer, phaseExport, alloc);
    dna3RBFSolverToRDF(fragment, *writer, report, alloc);
    // Materials.
    dna3TextureMapTypeToRDF(fragment, *writer, alloc);
    dna3TextureMapToRDF(fragment, *writer, report, alloc);
    dna3TextureMaskToRDF(fragment, *writer, alloc);
    dna3ShaderToRDF(fragment, *writer, report, alloc);
    dna3MeshShaderToRDF(fragment, *writer, report, alloc);
    // Aux.
    dna3JointSymmetryToRDF(fragment, *writer, report, alloc);
    dna3MeshSymmetryToRDF(fragment, *writer, report, alloc);
    dna3SkinTransferToRDF(fragment, *writer, report, alloc);
    dna3MixRegionToRDF(fragment, *writer, report, alloc);

    writer->write();
    return stream;
}

template<class TIds>
n2io::LengthType slotOfId(const TIds& ids, n2io::PersistentId id) {
    n2io::LengthType k = 0u;
    while (k < ids.length() && !(ids[k] == id)) {
        ++k;
    }
    return k;
}

// The name is read whole from the fragment by its slot, never from the
// walk's bytes: two names joined pass kRestoredRecordCapacity where each is
// short.
bool isRestoredAnimatedMapName(const ExportChoices&,
                               const dna3::Fragment& fragment,
                               n2io::UnitKey unit,
                               n2io::LengthType slot,
                               av::ConstArrayView<char>) {
    const auto maps = fragment.animatedMaps(unit.id);
    if (slot >= maps.names().length() || slot >= maps.textureMapIds().length() || slot >= maps.textureMaskIds().length()) {
        return false;
    }
    const auto text = maps.names()[slot];
    const auto textureMaps = fragment.textureMaps();
    const auto masks = fragment.textureMasks();
    const n2io::LengthType map = slotOfId(textureMaps.ids(), maps.textureMapIds()[slot]);
    const n2io::LengthType mask = slotOfId(masks.ids(), maps.textureMaskIds()[slot]);
    if (map >= textureMaps.names().length() || mask >= masks.names().length()) {
        return false;
    }
    std::size_t at = 0u;
    bool same = true;
    restoredAnimatedMapName(textureMaps.names()[map], masks.names()[mask], [&](const char* piece, std::size_t length) {
        same = same && at + length <= text.length() && (length == 0u || std::memcmp(text.data() + at, piece, length) == 0);
        at += length;
    });
    return same && at == text.length();
}

const Restored kRBFPoseScaleRestored{&kRestoredRBFPoseScale, sizeof(kRestoredRBFPoseScale), nullptr};
const Restored kRBFOutputControlWeightRestored{&kRestoredRBFOutputControlWeight,
                                               sizeof(kRestoredRBFOutputControlWeight),
                                               nullptr};

// Of the RDF's entries of the conversion's units the RDF import records
// again what the RDF export writes of them; another format's entry the
// export writes nothing of.
bool isRDFFormatEntry(const ExportChoices&,
                      const dna3::Fragment& fragment,
                      n2io::UnitKey unit,
                      n2io::LengthType slot,
                      av::ConstArrayView<char>) {
    return formatEntryOf(fragment, unit.type, slot, Format::RDF);
}

// Of the RDF's source entry the RDF import writes the field it holds no
// value of as kRestoredRDFSourceField.
bool restoresRDFSourceField(const ExportChoices& choices,
                            const dna3::Fragment& fragment,
                            n2io::UnitKey unit,
                            n2io::LengthType slot,
                            av::ConstArrayView<char> bytes) {
    return isRDFFormatEntry(choices, fragment, unit, slot, bytes) && bytes.data() != nullptr &&
           bytes.size() == sizeof(kRestoredRDFSourceField) &&
           std::memcmp(bytes.data(), &kRestoredRDFSourceField, sizeof(kRestoredRDFSourceField)) == 0;
}

// The RDF import states every part NoSymmetry, and a part of another stated
// side is PartBeyondFlatJointList's: an Invalid side the export writes the
// part under is not given back.
bool
restoresPartSide(const ExportChoices&, const dna3::Fragment&, n2io::UnitKey, n2io::LengthType, av::ConstArrayView<char> bytes) {
    return bytes.data() != nullptr && bytes.size() == sizeof(dna3::SymmetrySide) &&
           static_cast<dna3::SymmetrySide>(bytes[0]) != dna3::SymmetrySide::Invalid;
}

ExportChoices rdfExportChoices(const dna3::Fragment& fragment, const ExportConfig&, pma::MemoryResource* memRes) {
    return ExportChoices{impl::legacyGUIToRawMappingOf(fragment, Format::RDF, pma::PolyAllocator<char>{memRes}),
                         0u,
                         1u,
                         statesImportedLODSets(fragment, memRes)};
}

const Restored kRDFSourceFieldRestored{nullptr, 0u, restoresRDFSourceField};
const Restored kRDFFormatEntryRestored{nullptr, 0u, isRDFFormatEntry};
const Restored kAnimatedMapNameRestored{nullptr, 0u, isRestoredAnimatedMapName};
const Restored kPartSideRestored{nullptr, 0u, restoresPartSide};

}  // namespace

const HeldColumn kRDFHeld[] = {
    {dna3::units::fragmentMetadata, "nextOrdinalByObjectType", nullptr},  // the fragment's ordinal counters: no datum of the rig
    {dna3::units::descriptor, "databaseName", nullptr},
    {dna3::units::descriptor, "translationMeasure", nullptr},
    {dna3::units::descriptor, "rotationMeasure", nullptr},
    {dna3::units::descriptor, "coordinateSystem", nullptr},
    {dna3::units::descriptor, "rotationSequence", nullptr},
    {dna3::units::descriptor, "rotationSigns", nullptr},
    {dna3::units::descriptor, "faceWindingOrder", nullptr},
    {dna3::units::descriptor, "numLODs", nullptr},
    {dna3::units::descriptor, "lodSpans", &kImportedLODSetsRestored},
    {dna3::units::descriptor, "lodGapOffsets", &kNeverWritten},
    {dna3::units::descriptor, "lodGapLengths", &kNeverWritten},
    {dna3::units::descriptor, "lodGaps", &kNeverWritten},
    {dna3::units::descriptor, "assetName", &kNeverWritten},
    {dna3::units::descriptor, "metadataKeys", &kNeverWritten},
    {dna3::units::descriptor, "metadataValues", &kNeverWritten},
    {dna3::units::descriptor, "fragmentName", &kUnheld},
    {dna3::units::jointIdTable, "slotMap", nullptr},
    {dna3::units::jointIdTable, "names", nullptr},
    {dna3::units::jointIdTable, "parentIds", nullptr},
    {dna3::units::jointIdTable, "neutralTranslations", &kNeverWritten},
    {dna3::units::jointIdTable, "neutralRotations", &kNeverWritten},
    {dna3::units::jointIdTable, "neutralScales", &kNeverWritten},
    {dna3::units::jointIdTable, "neutralTranslationAttributes", &kNeverWritten},
    {dna3::units::jointIdTable, "neutralRotationAttributes", &kNeverWritten},
    {dna3::units::jointIdTable, "neutralScaleAttributes", &kNeverWritten},
    {dna3::units::guiControlIdTable, "slotMap", nullptr},
    {dna3::units::guiControlIdTable, "names", nullptr},
    {dna3::units::guiControlIdTable, "minValues", nullptr},
    {dna3::units::guiControlIdTable, "maxValues", nullptr},
    {dna3::units::guiIdTable, "slotMap", nullptr},
    {dna3::units::guiIdTable, "names", &kUnheld},
    {dna3::units::guiToRawMapping, "entries", &impl::kGUIToRawEntryRestored},
    {dna3::units::rawControlIdTable, "slotMap", nullptr},
    {dna3::units::rawControlIdTable, "names", nullptr},
    {dna3::units::rawControlIdTable, "minValues", nullptr},
    {dna3::units::rawControlIdTable, "maxValues", nullptr},
    {dna3::units::rawControlIdTable, "flags", nullptr},
    {dna3::units::blendShapeChannelIdTable, "slotMap", nullptr},
    {dna3::units::blendShapeChannelIdTable, "names", &kNeverWritten},
    {dna3::units::blendShapeChannelIdTable, "controlIds", &kNeverWritten},
    {dna3::units::meshBlendShapeChannelMapping, "entries", &kNeverWritten},
    {dna3::units::animatedMapIdTable, "slotMap", nullptr},
    {dna3::units::animatedMapIdTable, "names", &kAnimatedMapNameRestored},
    {dna3::units::animatedMapIdTable, "textureMapIds", nullptr},
    {dna3::units::animatedMapIdTable, "textureMaskIds", nullptr},
    {dna3::units::animatedMapMapping, "entries", nullptr},
    {dna3::units::expressionIdTable, "slotMap", nullptr},
    {dna3::units::expressionIdTable, "names", nullptr},
    {dna3::units::expressionIdTable, "types", nullptr},
    {dna3::units::expressionIdTable, "expressionPhaseIds", nullptr},
    {dna3::units::expressionPhaseIdTable, "slotMap", nullptr},
    {dna3::units::expressionPhaseIdTable, "names", nullptr},  // ExpressionPhaseNameNotRecordName
    {dna3::units::expressionPhaseIdTable, "flags", nullptr},
    {dna3::units::expressionPhaseIdTable, "drivingControlIds", nullptr},
    {dna3::units::expressionPhaseIdTable, "functionTypes", nullptr},
    {dna3::units::expressionPhaseIdTable, "inputPhaseIds", nullptr},
    {dna3::units::expressionPhaseIdTable, "multipliers", nullptr},
    {dna3::units::expressionPhaseIdTable, "splitJointIds", nullptr},
    {dna3::units::expressionPhaseIdTable, "splitMapIds", nullptr},
    {dna3::units::splitJointIdTable, "slotMap", nullptr},
    {dna3::units::splitJointIdTable, "names", &kNeverWritten},
    {dna3::units::splitJointIdTable, "multipliers", nullptr},
    {dna3::units::splitJointIdTable, "rotations", nullptr},
    {dna3::units::splitJointIdTable, "rotationAttributes", nullptr},
    {dna3::units::psdControlIdTable, "slotMap", nullptr},
    {dna3::units::psdControlIdTable, "names", nullptr},
    {dna3::units::psdControlIdTable, "inputControlIds", nullptr},
    {dna3::units::psdControlIdTable, "multipliers", nullptr},
    {dna3::units::psdDefinitionIdTable, "slotMap", nullptr},
    {dna3::units::psdDefinitionIdTable, "names", nullptr},
    {dna3::units::psdDefinitionIdTable, "complexExpressionPhaseIds", nullptr},
    {dna3::units::psdDefinitionIdTable, "targetExpressionPhaseIds", nullptr},
    {dna3::units::psdDefinitionIdTable, "correctiveExpressionPhaseIds", nullptr},
    {dna3::units::meshIdTable, "slotMap", nullptr},
    {dna3::units::meshIdTable, "names", nullptr},
    {dna3::units::meshIdTable, "flags", nullptr},
    {dna3::units::meshIdTable, "numVertices", nullptr},
    {dna3::units::meshIdTable, "numUVs", nullptr},
    {dna3::units::meshIdTable, "numFaces", nullptr},
    {dna3::units::meshIdTable, "maxInfluencesPerVertex", nullptr},
    {dna3::units::meshGeometry, "entries.meshId", nullptr},
    {dna3::units::meshGeometry, "entries.vertexLayouts", nullptr},
    {dna3::units::meshGeometry, "entries.faceOffsets", nullptr},
    {dna3::units::meshGeometry, "entries.faceLengths", nullptr},
    {dna3::units::meshGeometry, "entries.faceVertexLayoutIndices", nullptr},
    {dna3::units::meshGeometry, "entries.positions", &kUnheld},
    {dna3::units::meshGeometry, "entries.normals", &kUnheld},
    {dna3::units::meshGeometry, "entries.uvs", &kUnheld},
    {dna3::units::meshGeometry, "entries.uvSetIds", &kUnheld},
    {dna3::units::jointVisualMetadata, "jointIds", nullptr},  // the entries' joints, written by position
    {dna3::units::jointVisualMetadata, "colors", nullptr},
    {dna3::units::jointVisualMetadata, "radii", nullptr},
    {dna3::units::jointSymmetry, "jointIds", nullptr},  // the entries' joints, written by position
    {dna3::units::jointSymmetry, "mirrorJointIds", nullptr},
    {dna3::units::jointSymmetry, "sides", nullptr},
    {dna3::units::expressionPhaseMeshDeformation, "entries", nullptr},
    {dna3::units::meshSymmetry, "entries", nullptr},
    {dna3::units::splitMapIdTable, "slotMap", nullptr},
    {dna3::units::splitMapIdTable, "names", nullptr},
    {dna3::units::splitMapMask, "entries", nullptr},
    {dna3::units::textureMapTypeIdTable, "slotMap", nullptr},
    {dna3::units::textureMapTypeIdTable, "names", nullptr},
    {dna3::units::textureMapIdTable, "slotMap", nullptr},
    {dna3::units::textureMapIdTable, "names", nullptr},
    {dna3::units::textureMapIdTable, "textureMapTypeIds", nullptr},
    {dna3::units::textureMapIdTable, "isBaseFlags", nullptr},
    {dna3::units::textureMaskIdTable, "slotMap", nullptr},
    {dna3::units::textureMaskIdTable, "names", nullptr},
    {dna3::units::shaderIdTable, "slotMap", nullptr},
    {dna3::units::shaderIdTable, "names", nullptr},
    {dna3::units::shaderIdTable, "types", nullptr},
    {dna3::units::shaderIdTable, "inputs", nullptr},
    {dna3::units::shaderIdTable, "parameters", nullptr},
    {dna3::units::meshShaderAssignment, "entries", nullptr},
    {dna3::units::twistIdTable, "slotMap", nullptr},
    {dna3::units::twistIdTable, "names", &kNeverWritten},
    {dna3::units::twistIdTable, "axes", nullptr},  // TwistSwingAxisAndBlendWeightsNotDefault
    {dna3::units::twistIdTable, "inputJointIds", nullptr},
    {dna3::units::twistIdTable, "outputJointIds", nullptr},
    {dna3::units::twistIdTable, "blendWeights", nullptr},  // TwistSwingAxisAndBlendWeightsNotDefault
    {dna3::units::twistIdTable, "forms", nullptr},         // TwistSwingFormNotConsumerForm
    {dna3::units::swingIdTable, "slotMap", nullptr},
    {dna3::units::swingIdTable, "names", &kNeverWritten},
    {dna3::units::swingIdTable, "axes", nullptr},  // TwistSwingAxisAndBlendWeightsNotDefault
    {dna3::units::swingIdTable, "inputJointIds", nullptr},
    {dna3::units::swingIdTable, "outputJointIds", nullptr},
    {dna3::units::swingIdTable, "blendWeights", nullptr},  // TwistSwingAxisAndBlendWeightsNotDefault
    {dna3::units::swingIdTable, "forms", nullptr},         // TwistSwingFormNotConsumerForm
    {dna3::units::rbfControlIdTable, "slotMap", nullptr},
    {dna3::units::rbfControlIdTable, "names", nullptr},
    {dna3::units::rbfPoseIdTable, "slotMap", nullptr},
    {dna3::units::rbfPoseIdTable, "names", nullptr},
    {dna3::units::rbfPoseIdTable, "scales", &kRBFPoseScaleRestored},
    {dna3::units::rbfPoseIdTable, "outputControlWeights", &kRBFOutputControlWeightRestored},
    {dna3::units::rbfPoseIdTable, "inputControlIds", nullptr},
    {dna3::units::rbfPoseIdTable, "outputRBFControlIds", nullptr},
    {dna3::units::rbfSolverIdTable, "slotMap", nullptr},
    {dna3::units::rbfSolverIdTable, "names", nullptr},
    {dna3::units::rbfSolverIdTable, "solverTypes", nullptr},
    {dna3::units::rbfSolverIdTable, "distanceMethods", nullptr},
    {dna3::units::rbfSolverIdTable, "functionTypes", nullptr},
    {dna3::units::rbfSolverIdTable, "normalizeMethods", nullptr},      // RBFSolverNormalizeMethodUnheld
    {dna3::units::rbfSolverIdTable, "automaticRadiusModes", nullptr},  // RBFSolverAutomaticRadiusModeUnheld
    {dna3::units::rbfSolverIdTable, "axes", nullptr},                  // RBFSolverAxisUnheld
    {dna3::units::rbfSolverIdTable, "radii", nullptr},                 // RBFSolverRadiusUnheld
    {dna3::units::rbfSolverIdTable, "weightThresholds", nullptr},      // RBFSolverWeightThresholdUnheld
    {dna3::units::rbfSolverIdTable, "jointIds", nullptr},
    {dna3::units::rbfSolverIdTable, "attributes", nullptr},
    {dna3::units::rbfSolverIdTable, "rbfPoseIds", nullptr},
    {dna3::units::rbfSolverIdTable, "deltas", nullptr},  // RBFSolverDriverValuesUnheld
    {dna3::units::mlControlIdTable, "slotMap", nullptr},
    {dna3::units::mlControlIdTable, "names", nullptr},
    {dna3::units::uvSetIdTable, "slotMap", nullptr},  // ShaderInputUVSetUnheld
    {dna3::units::uvSetIdTable, "names", &kNeverWritten},
    {dna3::units::partIdTable, "slotMap", nullptr},
    {dna3::units::partIdTable, "names", nullptr},
    {dna3::units::partIdTable, "partTypeIds", &kNeverWritten},
    {dna3::units::partIdTable, "parentIds", nullptr},  // PartBeyondFlatJointList
    {dna3::units::partIdTable, "mirrorIds", nullptr},  // PartBeyondFlatJointList
    {dna3::units::partIdTable, "sides", &kPartSideRestored},
    {dna3::units::partIdTable, "vocabularyIds", nullptr},  // PartBeyondFlatJointList
    {dna3::units::partMembers, "partIds", nullptr},
    {dna3::units::partMembers, "objectTypes", nullptr},
    {dna3::units::partMembers, "memberIds", nullptr},
    {dna3::units::partMemberRoles, "partIds", nullptr},  // PartBeyondFlatJointList
    {dna3::units::partMemberRoles, "memberIds", &kUnheld},
    {dna3::units::partMemberRoles, "partRoleIds", &kUnheld},
    {dna3::units::mixRegionIdTable, "slotMap", &kCarriedAtWrittenUnits},
    {dna3::units::mixRegionIdTable, "names", &kCarriedAtWrittenUnits},
    {dna3::units::mixRegionIdTable, "jointIds", &kCarriedAtWrittenUnits},
    {dna3::units::mixRegionIdTable, "jointWeights", &kCarriedAtWrittenUnits},
    {dna3::units::mixRegionIdTable, "splitMapIds", &kCarriedAtWrittenUnits},
    {dna3::units::mixRegionIdTable, "mixRegionSetIds", &kCarriedAtWrittenUnits},
    {dna3::units::mixRegionSetIdTable, "slotMap", nullptr},
    {dna3::units::mixRegionSetIdTable, "names", &kNeverWritten},
    {dna3::units::skinTransfer, "entries", nullptr},
    {format::FormatSourceUnit::type(), "formatTags", &kRDFFormatEntryRestored},
    {format::FormatSourceUnit::type(), "databaseComplexities", &kRDFFormatEntryRestored},
    {format::FormatSourceUnit::type(), "fileGenerations", &kRDFSourceFieldRestored},
    {format::FormatSourceUnit::type(), "fileVersions", &kRDFSourceFieldRestored},
    {format::FormatSourceUnit::type(), "databaseMaxLODs", &kRDFSourceFieldRestored},
    {format::FormatOrderUnit::type(), "formatTags", &kRDFFormatEntryRestored},
    {format::FormatOrderUnit::type(), "objectTypes", &kRDFFormatEntryRestored},
    {format::FormatOrderUnit::type(), "orders", &kRDFFormatEntryRestored},
    {format::FormatOrderUnit::type(), "slotNames", &kRDFFormatEntryRestored},
    {format::FormatNameUnit::type(), "objectIds", &kRDFFormatEntryRestored},
    {format::FormatNameUnit::type(), "formatTags", &kRDFFormatEntryRestored},
    {format::FormatNameUnit::type(), "names", &kRDFFormatEntryRestored},
    {format::FormatLODSetUnit::type(), "objectIds", &kRDFFormatEntryRestored},
    {format::FormatLODSetUnit::type(), "formatTags", &kRDFFormatEntryRestored},
    {format::FormatLODSetUnit::type(), "lodSets", &kRDFFormatEntryRestored},
    {format::RDFMeshUnit::type(), "meshIds", nullptr},
    {format::RDFMeshUnit::type(), "numBlendShapeChannels", nullptr},
    {dna3::units::deltaBlock, nullptr, nullptr},
    {dna3::units::meshSkin, nullptr, nullptr},
    {dna3::units::blendShapeTargets, nullptr, nullptr},
    {dna3::units::transformConstraintIdTable, nullptr, nullptr},
    {dna3::units::directionConstraintIdTable, nullptr, nullptr},
    {dna3::units::extensionControlIdTable, nullptr, nullptr},
    {dna3::units::mlNetwork, nullptr, nullptr},
    {dna3::units::mlGather, nullptr, nullptr},
    {dna3::units::mlWeightedSum, nullptr, nullptr},
    {dna3::units::mlControlScatter, nullptr, nullptr},
    {dna3::units::mlGraphIdTable, nullptr, nullptr},
    {dna3::units::mlOperationIdTable, nullptr, nullptr},
    {dna3::units::vocabularyIdTable, nullptr, nullptr},
    {dna3::units::partTypeIdTable, nullptr, nullptr},
    {dna3::units::partRoleIdTable, nullptr, nullptr},
    {dna3::units::compositionIdTable, nullptr, nullptr},
    {dna3::units::externalObjectIdTable, nullptr, nullptr},
    {dna3::units::deltaGroupIdTable, nullptr, nullptr},
    {dna3::units::meshRegionIdTable, nullptr, nullptr},
    {dna3::units::mlTransformScatter, nullptr, nullptr},
};

const FragmentExport kRDFExport{"exportRDFStream",
                                formatLabel<Format::RDF>,
                                dna3FragmentToRDFStream,
                                kRDFHeld,
                                sizeof(kRDFHeld) / sizeof(kRDFHeld[0]),
                                rdfExportChoices};

bool exportRDFStream(const dna3::Fragment& fragment,
                     dna3::BoundedIOStream* output,
                     Report* report,
                     const ExportConfig* config,
                     pma::MemoryResource* memRes) {
    return exportFragment(kRDFExport, fragment, output, report, config, memRes);
}

}  // namespace dna3tools
