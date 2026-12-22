// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
//
// Out-of-line definitions for the dna3tools reader-API comparison. Every
// comparator ACCUMULATES: it walks its whole getter surface and appends each
// divergence to the shared Report, tagged by type (Content / Order /
// Repr / Coverage / Repair). Count guards record a Content divergence and clamp the
// following indexed loop to the smaller count, so a larger reader never
// indexes the smaller one out of range.

#include <dna3tools/Compare.h>

#include "dna3tools/Containers.h"
#include "dna3tools/DNAConversion.h"
#include "dna3tools/DNAReaderCompare.h"
#include "dna3tools/GUIToRaw.h"
#include "dna3tools/RDFReaderCompare.h"
#include "dna3tools/ReportAccess.h"

#include <n2io/Macros.h>
#include <tdm/Computations.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3tools {

namespace detail {

// Smaller of two counts - the OOB-safe bound for a loop indexing both readers.
template<class T>
inline T minCount(T a, T b) {
    return a < b ? a : b;
}

void compareDescriptor(Report& report, const dna::DescriptorReader& a, const dna::DescriptorReader& b) {
    if (a.getName() != b.getName()) {
        addEntry(report, Report::Code::StringMismatch, "getName()", "string mismatch");
    }
    if (a.getArchetype() != b.getArchetype()) {
        addEntry(report,
                 Report::Code::ScalarMismatch,
                 "getArchetype()",
                 scalarDetail(static_cast<int>(a.getArchetype()), static_cast<int>(b.getArchetype())));
    }
    if (a.getGender() != b.getGender()) {
        addEntry(report,
                 Report::Code::ScalarMismatch,
                 "getGender()",
                 scalarDetail(static_cast<int>(a.getGender()), static_cast<int>(b.getGender())));
    }
    if (a.getAge() != b.getAge()) {
        addEntry(report, Report::Code::ScalarMismatch, "getAge()", scalarDetail<int>(a.getAge(), b.getAge()));
    }
    const std::uint32_t metaN = cmpCount(report, "getMetaDataCount()", a.getMetaDataCount(), b.getMetaDataCount());
    for (std::uint32_t i = 0; i < metaN; ++i) {
        const auto ka = a.getMetaDataKey(i);
        const auto kb = b.getMetaDataKey(i);
        if (ka != kb) {
            char field[32];
            std::snprintf(field, sizeof(field), "getMetaDataKey(%u)", i);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
            continue;
        }
        const auto va = a.getMetaDataValue(ka.data());
        const auto vb = b.getMetaDataValue(kb.data());
        if (va != vb) {
            char field[64];
            std::snprintf(field, sizeof(field), "getMetaDataValue(key=%.*s)", impl::printedLength<128>(ka.size()), ka.data());
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
    }
    if (a.getTranslationUnit() != b.getTranslationUnit()) {
        addEntry(report, Report::Code::ScalarMismatch, "getTranslationUnit()", "enum mismatch");
    }
    if (a.getRotationUnit() != b.getRotationUnit()) {
        addEntry(report, Report::Code::ScalarMismatch, "getRotationUnit()", "enum mismatch");
    }
    if (a.getCoordinateSystem() != b.getCoordinateSystem()) {
        addEntry(report, Report::Code::TupleMismatch, "getCoordinateSystem()", "axis-triple mismatch");
    }
    if (a.getRotationSign() != b.getRotationSign()) {
        addEntry(report, Report::Code::TupleMismatch, "getRotationSign()", "sign-triple mismatch");
    }
    if (a.getRotationSequence() != b.getRotationSequence()) {
        addEntry(report, Report::Code::ScalarMismatch, "getRotationSequence()", "enum mismatch");
    }
    if (a.getFaceWindingOrder() != b.getFaceWindingOrder()) {
        addEntry(report, Report::Code::ScalarMismatch, "getFaceWindingOrder()", "enum mismatch");
    }
    if (a.getLODCount() != b.getLODCount()) {
        addEntry(report, Report::Code::ScalarMismatch, "getLODCount()", scalarDetail<int>(a.getLODCount(), b.getLODCount()));
    }
    if (a.getDBMaxLOD() != b.getDBMaxLOD()) {
        addEntry(report, Report::Code::ScalarMismatch, "getDBMaxLOD()", scalarDetail<int>(a.getDBMaxLOD(), b.getDBMaxLOD()));
    }
    if (a.getDBComplexity() != b.getDBComplexity()) {
        addEntry(report, Report::Code::StringMismatch, "getDBComplexity()", "string mismatch");
    }
    if (a.getDBName() != b.getDBName()) {
        addEntry(report, Report::Code::StringMismatch, "getDBName()", "string mismatch");
    }
}

// Whether two Euler triples of a Quaternion-flagged joint name one rotation
// within the re-encoding tolerance under the rig's conventions: a quaternion
// decode may spell a rotation as its wrapped or gimbal-equivalent triple
// (x + 180, 180 - y, z + 180), and near gimbal lock trades angle between the
// outer two, so the triples are compared as unit quaternions by the angle
// between them, 4 asin(|qa - qb| / 2). Which quaternions are one rotation
// follows how the runtime applies the kind: a neutral is composed whole, so
// q and -q are one; a delta is weighted toward identity from the hemisphere
// its own w names (the identity bias is w >= 0, each stored quaternion
// judged alone), so two deltas blend alike only when their w >= 0 forms
// agree - at a half turn (w ~ 0, +180 and -180 about an axis) opposite
// vector parts are one rotation that blends to opposite quarter turns.
enum class RotationKind {
    Neutral,
    Delta
};

static bool sameRotationWithinTolerance(const dna::Reader& flags,
                                        const dna::Vector3& ra,
                                        const dna::Vector3& rb,
                                        RotationKind kind) {
    const RotationConventions conventions{rotationMeasureToDNA3(flags.getRotationUnit()),
                                          flags.getRotationSequence(),
                                          flags.getRotationSign()};
    const auto quaternionOf = [&](const dna::Vector3& euler) {
        return tdm::vec4<double>{quaternionOfEuler(tdm::fvec3{euler.x, euler.y, euler.z}, conventions)};
    };
    auto qa = quaternionOf(ra);
    auto qb = quaternionOf(rb);
    if (kind == RotationKind::Neutral) {
        if (tdm::dot(qa, qb) < 0.0) {
            qb = -qb;
        }
    } else {
        if (qa[3] < 0.0) {
            qa = -qa;
        }
        if (qb[3] < 0.0) {
            qb = -qb;
        }
    }
    const double halfChord = 0.5 * tdm::length(qa - qb);
    return withinReencodedRotationTolerance(static_cast<float>(4.0 * std::asin(std::min(halfChord, 1.0))));
}

// Whether legacy joint output index `outputIndex` (joint * 9 + attribute
// slot) is a rotation slot of a joint `flags` marks Quaternion.
static bool reencodedRotationSlot(const dna::Reader& flags, std::uint16_t outputIndex) {
    const std::uint16_t joint = static_cast<std::uint16_t>(outputIndex / 9u);
    const std::uint16_t slot = static_cast<std::uint16_t>(outputIndex % 9u);
    return slot >= 3u && slot < 6u && joint < flags.getJointCount() &&
           flags.getJointRotationRepresentation(joint) == dna::RotationRepresentation::Quaternion;
}

void compareDefinition(Report& report, const dna::DefinitionReader& a, const dna::DefinitionReader& b, const dna::Reader& flags) {
    const std::uint16_t lodN = minCount(a.getLODCount(), b.getLODCount());

    const std::uint16_t guiN = cmpCount(report, "getGUIControlCount()", a.getGUIControlCount(), b.getGUIControlCount());
    for (std::uint16_t i = 0; i < guiN; ++i) {
        if (a.getGUIControlName(i) != b.getGUIControlName(i)) {
            char field[32];
            std::snprintf(field, sizeof(field), "getGUIControlName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
    }
    const std::uint16_t rawN = cmpCount(report, "getRawControlCount()", a.getRawControlCount(), b.getRawControlCount());
    for (std::uint16_t i = 0; i < rawN; ++i) {
        if (a.getRawControlName(i) != b.getRawControlName(i)) {
            char field[32];
            std::snprintf(field, sizeof(field), "getRawControlName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
    }
    const std::uint16_t jointN = cmpCount(report, "getJointCount()", a.getJointCount(), b.getJointCount());
    // A side stating unequal component arrays is one Content entry naming
    // it, and no neutral transform is read.
    const auto neutralsEqual = [&report](const dna::DefinitionReader& side, const char* detail) {
        const NeutralJointComponents unequal = unequalNeutralJointComponents(side);
        if (unequal.transform == NeutralJointComponents::Transform::None) {
            return true;
        }
        addEntry(report,
                 Report::Code::ArrayMismatch,
                 unequal.transform == NeutralJointComponents::Transform::Translation
                     ? "getNeutralJointTranslationXs() / Ys() / Zs()"
                     : "getNeutralJointRotationXs() / Ys() / Zs()",
                 detail);
        return false;
    };
    const bool expectedEqual = neutralsEqual(a, "component arrays of unequal length (expected)");
    const bool gotEqual = neutralsEqual(b, "component arrays of unequal length (got)");
    const bool neutralsRead = expectedEqual && gotEqual;
    // A neutral transform past the stated arrays reads as zeros, so a side
    // stating fewer than the other differs in the stated length alone.
    if (neutralsRead) {
        cmpCount(report,
                 "getNeutralJointTranslationXs().size()",
                 a.getNeutralJointTranslationXs().size(),
                 b.getNeutralJointTranslationXs().size());
        cmpCount(report,
                 "getNeutralJointRotationXs().size()",
                 a.getNeutralJointRotationXs().size(),
                 b.getNeutralJointRotationXs().size());
    }
    // Index-exact: the ordinal-preserving round-trip keeps DNA's flat-global
    // joint order, so position i is the same joint on both sides.
    for (std::uint16_t i = 0; i < jointN; ++i) {
        char field[80];
        if (a.getJointName(i) != b.getJointName(i)) {
            std::snprintf(field, sizeof(field), "getJointName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
        if (a.getJointParentIndex(i) != b.getJointParentIndex(i)) {
            std::snprintf(field, sizeof(field), "getJointParentIndex(%u)", i);
            addEntry(report,
                     Report::Code::ScalarMismatch,
                     field,
                     scalarDetail<int>(a.getJointParentIndex(i), b.getJointParentIndex(i)));
        }
        if (!neutralsRead) {
            continue;
        }
        const auto ta = a.getNeutralJointTranslation(i);
        const auto tb = b.getNeutralJointTranslation(i);
        const auto ra = a.getNeutralJointRotation(i);
        const auto rb = b.getNeutralJointRotation(i);
        const bool translationEqual = sameBits(ta.x, tb.x) && sameBits(ta.y, tb.y) && sameBits(ta.z, tb.z);
        const bool rotationEqual = sameBits(ra.x, rb.x) && sameBits(ra.y, rb.y) && sameBits(ra.z, rb.z);
        if (!translationEqual || !rotationEqual) {
            const bool reencoded = translationEqual &&
                                   flags.getJointRotationRepresentation(i) == dna::RotationRepresentation::Quaternion &&
                                   sameRotationWithinTolerance(flags, ra, rb, RotationKind::Neutral);
            std::snprintf(field, sizeof(field), "getNeutralJointTranslation(%u) / getNeutralJointRotation(%u)", i, i);
            addEntry(report,
                     reencoded ? Report::Code::RotationsEqualWithinTolerance : Report::Code::TupleMismatch,
                     field,
                     reencoded ? "re-encoded neutral rotation: the same rotation within tolerance" : "neutralT/R values differ");
        }
    }
    // Per-LOD membership compared as multisets: the round-trip canonicalizes to
    // ascending order, so an order-only difference records Order, not Content.
    for (std::uint16_t lod = 0; lod < lodN; ++lod) {
        char field[48];
        std::snprintf(field, sizeof(field), "getJointIndicesForLOD(lod=%u)", lod);
        cmpIndexSet(report, field, a.getJointIndicesForLOD(lod), b.getJointIndicesForLOD(lod));
    }
    const std::uint16_t bscN =
        cmpCount(report, "getBlendShapeChannelCount()", a.getBlendShapeChannelCount(), b.getBlendShapeChannelCount());
    for (std::uint16_t i = 0; i < bscN; ++i) {
        if (a.getBlendShapeChannelName(i) != b.getBlendShapeChannelName(i)) {
            char field[48];
            std::snprintf(field, sizeof(field), "getBlendShapeChannelName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
    }
    for (std::uint16_t lod = 0; lod < lodN; ++lod) {
        char field[56];
        std::snprintf(field, sizeof(field), "getLODBlendShapeChannelIndices(lod=%u)", lod);
        cmpIndexSet(report, field, a.getBlendShapeChannelIndicesForLOD(lod), b.getBlendShapeChannelIndicesForLOD(lod));
    }
    const std::uint16_t amN = cmpCount(report, "getAnimatedMapCount()", a.getAnimatedMapCount(), b.getAnimatedMapCount());
    for (std::uint16_t i = 0; i < amN; ++i) {
        if (a.getAnimatedMapName(i) != b.getAnimatedMapName(i)) {
            char field[48];
            std::snprintf(field, sizeof(field), "getAnimatedMapName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
    }
    for (std::uint16_t lod = 0; lod < lodN; ++lod) {
        char field[48];
        std::snprintf(field, sizeof(field), "getAnimatedMapIndicesForLOD(lod=%u)", lod);
        cmpIndexSet(report, field, a.getAnimatedMapIndicesForLOD(lod), b.getAnimatedMapIndicesForLOD(lod));
    }
    const std::uint16_t meshN = cmpCount(report, "getMeshCount()", a.getMeshCount(), b.getMeshCount());
    for (std::uint16_t i = 0; i < meshN; ++i) {
        if (a.getMeshName(i) != b.getMeshName(i)) {
            char field[32];
            std::snprintf(field, sizeof(field), "getMeshName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
    }
    for (std::uint16_t lod = 0; lod < lodN; ++lod) {
        char field[48];
        std::snprintf(field, sizeof(field), "getMeshIndicesForLOD(lod=%u)", lod);
        cmpIndexSet(report, field, a.getMeshIndicesForLOD(lod), b.getMeshIndicesForLOD(lod));
    }
    // Mesh <-> BlendShapeChannel mapping: flat (meshIndex, channelIndex) pairs.
    const std::uint16_t mbscN = cmpCount(report,
                                         "getMeshBlendShapeChannelMappingCount()",
                                         a.getMeshBlendShapeChannelMappingCount(),
                                         b.getMeshBlendShapeChannelMappingCount());
    for (std::uint16_t i = 0; i < mbscN; ++i) {
        const auto ma = a.getMeshBlendShapeChannelMapping(i);
        const auto mb = b.getMeshBlendShapeChannelMapping(i);
        if (ma.meshIndex != mb.meshIndex || ma.blendShapeChannelIndex != mb.blendShapeChannelIndex) {
            char field[64];
            std::snprintf(field, sizeof(field), "getMeshBlendShapeChannelMapping(%u)", i);
            addEntry(report, Report::Code::TupleMismatch, field, "pair mismatch");
        }
    }
    for (std::uint16_t lod = 0; lod < lodN; ++lod) {
        char field[64];
        std::snprintf(field, sizeof(field), "getMeshBlendShapeChannelMappingIndicesForLOD(lod=%u)", lod);
        cmpIndexSet(report,
                    field,
                    a.getMeshBlendShapeChannelMappingIndicesForLOD(lod),
                    b.getMeshBlendShapeChannelMappingIndicesForLOD(lod));
    }
}

// A joint group's row-major [outputs x inputs] values: byte-exact is a
// match; otherwise every cell is byte-exact except the rotation rows of
// Quaternion-flagged joints, whose per-column Euler triples (a missing row
// reading 0) must name the same rotation within the re-encoding tolerance -
// Reencoded; anything else is Content. The triple is the one the legacy
// runtime's quaternion builder forms: it reads the group's first LOD-0-count
// rows alone (a row beyond them is a plain cell) and assigns the rows to the
// joint's angles in order after the optimizer dropped every all-zero row,
// so a component's row is its LAST row with a nonzero cell, judged on each
// side alone; a row in charge on neither side is a plain cell, equal by
// value (the sign of a zero is a re-encoding the runtime never reads). A
// column's activity - any cell above the pruning threshold among the rows
// that builder sees, the rotation rows of Quaternion-flagged joints alone,
// in a LOD's row prefix or the whole group - must also agree per LOD and
// overall: the optimizer moves an inactive column to the tail by a swap,
// which reorders the active columns the quaternion accumulation multiplies
// in stored order, so a zero turned epsilon that wakes a column changes
// other joints' composed rotations at every LOD and is Content whatever its
// angle, while one inside a column another rotation cell keeps active is
// rounding; a translation or scale row in the column keeps nothing active,
// the builder never sees it. The joints a LOD evaluates must agree too: the
// builder orders its joints by their last live row and a LOD evaluates them
// up to the joint owning the last live row of its prefix, so a
// tolerance-sized cell that kills or revives a row moves another joint,
// with its whole rotation, out of or into the LOD's output. The threshold
// judged is the runtime's default of 0, the
// one the tool can know: a consumer who raises it has fewer active columns
// on both sides, so a flip judged here is conservative, while a cell within
// the tolerance of the raised threshold on one side and across it on the
// other is a reorder this reads as Reencoded.
static void cmpJointGroupValuesReencoded(Report& report,
                                         const char* where,
                                         const dna::BehaviorReader& a,
                                         const dna::BehaviorReader& b,
                                         std::uint16_t group,
                                         const dna::Reader& flags) {
    const auto valuesA = a.getJointGroupValues(group);
    const auto valuesB = b.getJointGroupValues(group);
    if (memcmpEq(valuesA, valuesB)) {
        return;
    }
    const auto outputs = a.getJointGroupOutputIndices(group);
    const std::size_t columns = a.getJointGroupInputIndices(group).size();
    const std::size_t rows = outputs.size();
    if (valuesA.size() != valuesB.size() || columns == 0u || valuesA.size() != rows * columns) {
        addEntry(report, Report::Code::ArrayMismatch, where, "array mismatch");
        return;
    }
    const auto lods = a.getJointGroupLODs(group);
    const std::size_t rows0 = (lods.size() != 0u && lods[0] < rows) ? lods[0] : rows;
    const std::size_t npos = rows;
    const auto rotationSlot = [&](std::size_t r) { return r < rows0 && reencodedRotationSlot(flags, outputs[r]); };
    const auto live = [columns](av::ConstArrayView<float> values, std::size_t row) {
        for (std::size_t c = 0; c < columns; ++c) {
            if (std::fabs(values[row * columns + c]) > 0.0f) {
                return true;
            }
        }
        return false;
    };
    const av::ConstArrayView<float> values[2] = {valuesA, valuesB};
    // Per flagged joint and side, the row in charge of each rotation slot (npos: none).
    struct RotationRows {
        std::uint16_t joint;
        std::size_t row[2][3];
    };
    const auto lastRowOf = [npos](const RotationRows& entry, std::size_t side) {
        std::size_t last = npos;
        for (std::size_t k = 0; k < 3u; ++k) {
            if (entry.row[side][k] != npos && (last == npos || entry.row[side][k] > last)) {
                last = entry.row[side][k];
            }
        }
        return last;
    };
    const pma::PolyAllocator<char> alloc{ReportAccess::memoryResource(report)};
    pma::Vector<RotationRows> joints{alloc};
    pma::Vector<std::size_t> jointOfRow(rows, npos, alloc);
    pma::Vector<bool> inCharge(rows, false, alloc);
    for (std::size_t r = 0; r < rows; ++r) {
        if (!rotationSlot(r)) {
            continue;
        }
        const std::uint16_t joint = static_cast<std::uint16_t>(outputs[r] / 9u);
        const std::size_t component = static_cast<std::size_t>(outputs[r] % 9u) - 3u;
        std::size_t j = 0;
        for (; j < joints.size() && joints[j].joint != joint; ++j) {
        }
        if (j == joints.size()) {
            joints.push_back(RotationRows{joint, {{npos, npos, npos}, {npos, npos, npos}}});
        }
        jointOfRow[r] = j;
        for (std::size_t side = 0; side < 2u; ++side) {
            if (live(values[side], r)) {
                joints[j].row[side][component] = r;
            }
        }
    }
    for (const auto& entry : joints) {
        for (std::size_t side = 0; side < 2u; ++side) {
            for (std::size_t k = 0; k < 3u; ++k) {
                if (entry.row[side][k] != npos) {
                    inCharge[entry.row[side][k]] = true;
                }
            }
        }
    }
    bool tolerated = false;
    for (std::size_t r = 0; r < rows; ++r) {
        if (inCharge[r]) {
            continue;
        }
        const bool byValue = rotationSlot(r);
        for (std::size_t c = 0; c < columns; ++c) {
            const float va = valuesA[r * columns + c];
            const float vb = valuesB[r * columns + c];
            if (sameBits(va, vb)) {
                continue;
            }
            if (!byValue || !(va == vb)) {
                addEntry(report, Report::Code::ArrayMismatch, where, "array mismatch");
                return;
            }
            tolerated = true;
        }
    }
    const auto columnActive = [&](std::size_t side, std::size_t column, std::size_t prefix) {
        for (std::size_t r = 0; r < prefix; ++r) {
            if (rotationSlot(r) && std::fabs(values[side][r * columns + column]) > 0.0f) {
                return true;
            }
        }
        return false;
    };
    const auto lastLive = [&](std::size_t side, std::size_t prefix) {
        std::size_t last = npos;
        for (std::size_t r = 0; r < prefix; ++r) {
            if (rotationSlot(r) && live(values[side], r)) {
                last = r;
            }
        }
        return last;
    };
    const auto prefixAgrees = [&](std::size_t prefix) {
        for (std::size_t c = 0; c < columns; ++c) {
            if (columnActive(0, c, prefix) != columnActive(1, c, prefix)) {
                return false;
            }
        }
        const std::size_t lastA = lastLive(0, prefix);
        const std::size_t lastB = lastLive(1, prefix);
        if ((lastA == npos) != (lastB == npos)) {
            return false;
        }
        if (lastA == npos) {
            return true;
        }
        const std::size_t boundA = lastRowOf(joints[jointOfRow[lastA]], 0);
        const std::size_t boundB = lastRowOf(joints[jointOfRow[lastB]], 1);
        for (const auto& entry : joints) {
            const std::size_t lastOfA = lastRowOf(entry, 0);
            const std::size_t lastOfB = lastRowOf(entry, 1);
            const bool inA = lastOfA != npos && lastOfA <= boundA;
            const bool inB = lastOfB != npos && lastOfB <= boundB;
            if (inA != inB) {
                return false;
            }
        }
        return true;
    };
    bool agrees = prefixAgrees(rows0);
    for (const std::uint16_t numLODRows : lods) {
        agrees = agrees && prefixAgrees(numLODRows < rows0 ? numLODRows : rows0);
    }
    if (!agrees) {
        addEntry(report, Report::Code::ArrayMismatch, where, "array mismatch");
        return;
    }
    for (const auto& entry : joints) {
        for (std::size_t c = 0; c < columns; ++c) {
            float ea[3] = {0.0f, 0.0f, 0.0f};
            float eb[3] = {0.0f, 0.0f, 0.0f};
            bool same = true;
            for (std::size_t k = 0; k < 3u; ++k) {
                if (entry.row[0][k] != npos) {
                    ea[k] = valuesA[entry.row[0][k] * columns + c];
                }
                if (entry.row[1][k] != npos) {
                    eb[k] = valuesB[entry.row[1][k] * columns + c];
                }
                same = same && sameBits(ea[k], eb[k]);
            }
            if (same) {
                continue;
            }
            if (!sameRotationWithinTolerance(flags,
                                             dna::Vector3{ea[0], ea[1], ea[2]},
                                             dna::Vector3{eb[0], eb[1], eb[2]},
                                             RotationKind::Delta)) {
                addEntry(report, Report::Code::ArrayMismatch, where, "array mismatch");
                return;
            }
            tolerated = true;
        }
    }
    if (tolerated) {
        addEntry(report,
                 Report::Code::RotationsEqualWithinTolerance,
                 where,
                 "re-encoded rotation rows name the same rotations within tolerance");
    }
}

// The legacy evaluator applies the blend-shape channel rows of a LOD's
// prefix in order, the last row naming a channel stating its value, and
// DNA3 holds one driver per channel with no row order across channels. Two
// lists with the same rows under each LOD prefix, one channel's rows in the
// same order, are read alike: Order; anything else is Content per array -
// rows under two prefix tables unequal in length included, the shorter
// stating no prefix for the LOD it lacks.
static void cmpBlendShapeChannelRows(Report& report, const dna::BehaviorReader& a, const dna::BehaviorReader& b) {
    const auto insA = a.getBlendShapeChannelInputIndices();
    const auto insB = b.getBlendShapeChannelInputIndices();
    const auto outsA = a.getBlendShapeChannelOutputIndices();
    const auto outsB = b.getBlendShapeChannelOutputIndices();
    const bool insEqual = memcmpEq(insA, insB);
    const bool outsEqual = memcmpEq(outsA, outsB);
    if (insEqual && outsEqual) {
        return;
    }
    const auto lods = a.getBlendShapeChannelLODs();
    bool readAlike = insA.size() == insB.size() && outsA.size() == outsB.size() && insA.size() == outsA.size() &&
                     memcmpEq(lods, b.getBlendShapeChannelLODs());
    if (readAlike) {
        const pma::PolyAllocator<char> alloc{ReportAccess::memoryResource(report)};
        // The rows by the LODs listing them, then by channel; stable, so
        // one channel's rows keep their order.
        const auto listingLods = [&lods](std::uint32_t row) {
            return std::count_if(lods.begin(), lods.end(), [row](std::uint16_t rows) { return row < rows; });
        };
        const auto ordered = [&](av::ConstArrayView<std::uint16_t> outs) {
            pma::Vector<std::uint32_t> order{alloc};
            order.resize(outs.size());
            for (std::size_t row = 0; row < order.size(); ++row) {
                order[row] = static_cast<std::uint32_t>(row);
            }
            std::stable_sort(order.begin(), order.end(), [&](std::uint32_t x, std::uint32_t y) {
                const auto lodsX = listingLods(x);
                const auto lodsY = listingLods(y);
                return lodsX != lodsY ? lodsX > lodsY : outs[x] < outs[y];
            });
            return order;
        };
        const auto orderA = ordered(outsA);
        const auto orderB = ordered(outsB);
        for (std::size_t k = 0; k < orderA.size() && readAlike; ++k) {
            readAlike = insA[orderA[k]] == insB[orderB[k]] && outsA[orderA[k]] == outsB[orderB[k]];
        }
    }
    const Report::Code code = readAlike ? Report::Code::ListReordered : Report::Code::ArrayMismatch;
    const char* const detail = readAlike ? "same rows under each LOD prefix, different order" : "array mismatch";
    if (!insEqual) {
        addEntry(report, code, "getBlendShapeChannelInputIndices()", detail);
    }
    if (!outsEqual) {
        addEntry(report, code, "getBlendShapeChannelOutputIndices()", detail);
    }
}

// Two conditional tables whose entries both evaluators read alike: one
// Repair entry for the bands `a` states with from past to and `b` with the
// two swapped, one Content entry for the inverse.
static void cmpBandSpellings(Report& report,
                             const char* fields,
                             const impl::LegacyGUIToRawList& a,
                             const impl::LegacyGUIToRawList& b) {
    const pma::PolyAllocator<char> alloc{ReportAccess::memoryResource(report)};
    char detail[80];
    const std::size_t numSwapped = impl::numBandsReversedApart(a, b, alloc);
    if (numSwapped != 0u) {
        std::snprintf(detail, sizeof(detail), "%zu band(s) stated with from past to, swapped", numSwapped);
        addEntry(report, Report::Code::BandsStatedReversed, fields, detail);
    }
    const std::size_t numReversed = impl::numBandsReversedApart(b, a, alloc);
    if (numReversed != 0u) {
        std::snprintf(detail, sizeof(detail), "%zu band(s) reversed", numReversed);
        addEntry(report, Report::Code::ArrayMismatch, fields, detail);
    }
}

static bool guiToRawColumnsParallel(const dna::BehaviorReader& r) {
    const std::size_t length = r.getGUIToRawInputIndices().size();
    return r.getGUIToRawOutputIndices().size() == length && r.getGUIToRawFromValues().size() == length &&
           r.getGUIToRawToValues().size() == length && r.getGUIToRawSlopeValues().size() == length &&
           r.getGUIToRawCutValues().size() == length;
}

// The mapping's entries are stored per LOD unit, with no order across
// units: lists the evaluators read alike (Same, or Reordered: Order)
// compare their bands' spellings; anything else is Content per array.
static void cmpGUIToRaw(Report& report, const dna::BehaviorReader& a, const dna::BehaviorReader& b) {
    const pma::PolyAllocator<char> alloc{ReportAccess::memoryResource(report)};
    const auto listA = impl::dnaGUIToRawList(a, alloc);
    const auto listB = impl::dnaGUIToRawList(b, alloc);
    const auto verdict = guiToRawColumnsParallel(a) && guiToRawColumnsParallel(b)
                             ? impl::compareLegacyGUIToRawLists(listA, listB, alloc)
                             : impl::GUIToRawListVerdict::Different;
    if (verdict == impl::GUIToRawListVerdict::Reordered) {
        addEntry(report,
                 Report::Code::GUIToRawComponentsInterleavedDifferently,
                 "getGUIToRawInputIndices() / OutputIndices / FromValues / ToValues / SlopeValues / CutValues",
                 "same entries, each component's in order and in the same runs, the components interleaved differently");
    }
    if (verdict == impl::GUIToRawListVerdict::Same || verdict == impl::GUIToRawListVerdict::Reordered) {
        cmpBandSpellings(report, "getGUIToRawFromValues() / ToValues", listA, listB);
        return;
    }
    checkArr(report, "getGUIToRawInputIndices()", a.getGUIToRawInputIndices(), b.getGUIToRawInputIndices());
    checkArr(report, "getGUIToRawOutputIndices()", a.getGUIToRawOutputIndices(), b.getGUIToRawOutputIndices());
    checkArr(report, "getGUIToRawFromValues()", a.getGUIToRawFromValues(), b.getGUIToRawFromValues());
    checkArr(report, "getGUIToRawToValues()", a.getGUIToRawToValues(), b.getGUIToRawToValues());
    checkArr(report, "getGUIToRawSlopeValues()", a.getGUIToRawSlopeValues(), b.getGUIToRawSlopeValues());
    checkArr(report, "getGUIToRawCutValues()", a.getGUIToRawCutValues(), b.getGUIToRawCutValues());
}

static bool animatedMapColumnsParallel(const dna::BehaviorReader& r) {
    const std::size_t length = r.getAnimatedMapInputIndices().size();
    return r.getAnimatedMapOutputIndices().size() == length && r.getAnimatedMapFromValues().size() == length &&
           r.getAnimatedMapToValues().size() == length && r.getAnimatedMapSlopeValues().size() == length &&
           r.getAnimatedMapCutValues().size() == length;
}

// The animated map entries of `r`, whose columns are parallel, in a GUI-to-raw
// list's columns: the one conditional table both evaluators read.
static impl::LegacyGUIToRawList animatedMapListOf(const dna::BehaviorReader& r, const pma::PolyAllocator<char>& alloc) {
    impl::LegacyGUIToRawList list{alloc};
    const auto ins = r.getAnimatedMapInputIndices();
    for (std::size_t k = 0; k < ins.size(); ++k) {
        list.add(ins[k],
                 r.getAnimatedMapOutputIndices()[k],
                 r.getAnimatedMapFromValues()[k],
                 r.getAnimatedMapToValues()[k],
                 r.getAnimatedMapSlopeValues()[k],
                 r.getAnimatedMapCutValues()[k]);
    }
    return list;
}

// Entries the evaluators read alike position by position compare their bands'
// spellings; anything else is Content per array.
static void cmpAnimatedMapEntries(Report& report, const dna::BehaviorReader& a, const dna::BehaviorReader& b) {
    if (animatedMapColumnsParallel(a) && animatedMapColumnsParallel(b)) {
        const pma::PolyAllocator<char> alloc{ReportAccess::memoryResource(report)};
        const auto listA = animatedMapListOf(a, alloc);
        const auto listB = animatedMapListOf(b, alloc);
        if (impl::compareLegacyGUIToRawLists(listA, listB, alloc) == impl::GUIToRawListVerdict::Same) {
            cmpBandSpellings(report, "getAnimatedMapFromValues() / ToValues", listA, listB);
            return;
        }
    }
    checkArr(report, "getAnimatedMapInputIndices()", a.getAnimatedMapInputIndices(), b.getAnimatedMapInputIndices());
    checkArr(report, "getAnimatedMapOutputIndices()", a.getAnimatedMapOutputIndices(), b.getAnimatedMapOutputIndices());
    checkArr(report, "getAnimatedMapFromValues()", a.getAnimatedMapFromValues(), b.getAnimatedMapFromValues());
    checkArr(report, "getAnimatedMapToValues()", a.getAnimatedMapToValues(), b.getAnimatedMapToValues());
    checkArr(report, "getAnimatedMapSlopeValues()", a.getAnimatedMapSlopeValues(), b.getAnimatedMapSlopeValues());
    checkArr(report, "getAnimatedMapCutValues()", a.getAnimatedMapCutValues(), b.getAnimatedMapCutValues());
}

void compareBehavior(Report& report,
                     const dna::BehaviorReader& a,
                     const dna::BehaviorReader& b,
                     std::uint16_t numLODs,
                     const dna::Reader& flags) {
    cmpGUIToRaw(report, a, b);
    if (a.getPSDCount() != b.getPSDCount()) {
        addEntry(report, Report::Code::ScalarMismatch, "getPSDCount()", scalarDetail<int>(a.getPSDCount(), b.getPSDCount()));
    }
    checkArr(report, "getPSDRowIndices()", a.getPSDRowIndices(), b.getPSDRowIndices());
    checkArr(report, "getPSDColumnIndices()", a.getPSDColumnIndices(), b.getPSDColumnIndices());
    checkArr(report, "getPSDValues()", a.getPSDValues(), b.getPSDValues());
    if (a.getJointRowCount() != b.getJointRowCount()) {
        addEntry(report,
                 Report::Code::ScalarMismatch,
                 "getJointRowCount()",
                 scalarDetail<int>(a.getJointRowCount(), b.getJointRowCount()));
    }
    // jointColumnCount is a derived matrix width, not payload: the reverse
    // converter recomputes it over the full combined-control space and may widen
    // it (unreferenced tail columns). Widening is lossless - the per-group input
    // indices below pin the real column references - so it is Repr; only a
    // narrower count is a Content loss.
    if (b.getJointColumnCount() < a.getJointColumnCount()) {
        addEntry(report,
                 Report::Code::ScalarMismatch,
                 "getJointColumnCount()",
                 scalarDetail<int>(a.getJointColumnCount(), b.getJointColumnCount()));
    } else if (b.getJointColumnCount() > a.getJointColumnCount()) {
        addEntry(report,
                 Report::Code::NonRigScalarMismatch,
                 "getJointColumnCount()",
                 scalarDetail<int>(a.getJointColumnCount(), b.getJointColumnCount()));
    }
    for (std::uint16_t lod = 0; lod < numLODs; ++lod) {
        char field[56];
        std::snprintf(field, sizeof(field), "getJointVariableAttributeIndices(lod=%u)", lod);
        cmpArray(report, field, a.getJointVariableAttributeIndices(lod), b.getJointVariableAttributeIndices(lod));
    }
    const std::uint16_t jgN = cmpCount(report, "getJointGroupCount()", a.getJointGroupCount(), b.getJointGroupCount());
    for (std::uint16_t g = 0; g < jgN; ++g) {
        char field[64];
        std::snprintf(field, sizeof(field), "getJointGroupLODs(group=%u)", g);
        cmpArray(report, field, a.getJointGroupLODs(g), b.getJointGroupLODs(g));
        std::snprintf(field, sizeof(field), "getJointGroupInputIndices(group=%u)", g);
        cmpArray(report, field, a.getJointGroupInputIndices(g), b.getJointGroupInputIndices(g));
        std::snprintf(field, sizeof(field), "getJointGroupOutputIndices(group=%u)", g);
        cmpArray(report, field, a.getJointGroupOutputIndices(g), b.getJointGroupOutputIndices(g));
        std::snprintf(field, sizeof(field), "getJointGroupValues(group=%u)", g);
        cmpJointGroupValuesReencoded(report, field, a, b, g, flags);
        // jointIndices: DNA3 canonicalizes the list on import (delta-matrix
        // row order, first appearance; rows-less static declarations are
        // dropped - the joints table owns static joints), so both sides are
        // reduced to that canonical form before comparing. Output indices
        // are compared exactly above, so the rows themselves stay guarded.
        std::snprintf(field, sizeof(field), "getJointGroupJointIndices(group=%u)", g);
        {
            auto canonical = [&report](av::ConstArrayView<std::uint16_t> outputs) {
                pma::Vector<std::uint16_t> joints{pma::PolyAllocator<char>{ReportAccess::memoryResource(report)}};
                for (std::size_t r = 0; r < outputs.size(); ++r) {
                    const std::uint16_t jointIdx = static_cast<std::uint16_t>(outputs[r] / 9u);
                    if (std::find(joints.begin(), joints.end(), jointIdx) == joints.end()) {
                        joints.push_back(jointIdx);
                    }
                }
                return joints;
            };
            const auto canonicalA = canonical(a.getJointGroupOutputIndices(g));
            const auto canonicalB = canonical(b.getJointGroupOutputIndices(g));
            cmpArray(report,
                     field,
                     av::ConstArrayView<std::uint16_t>{canonicalA.data(), canonicalA.size()},
                     av::ConstArrayView<std::uint16_t>{canonicalB.data(), canonicalB.size()});
            // A declared list lacking a joint its own rows name is malformed,
            // judged as a mandatory list is; a joint both sides lack is no
            // divergence.
            const auto declaredA = a.getJointGroupJointIndices(g);
            const auto declaredB = b.getJointGroupJointIndices(g);
            const auto lacksWhatTheOtherDeclares = [](av::ConstArrayView<std::uint16_t> declared,
                                                      const pma::Vector<std::uint16_t>& rowJoints,
                                                      av::ConstArrayView<std::uint16_t> other) {
                for (const std::uint16_t jointIdx : rowJoints) {
                    if (std::find(declared.begin(), declared.end(), jointIdx) == declared.end() &&
                        std::find(other.begin(), other.end(), jointIdx) != other.end()) {
                        return true;
                    }
                }
                return false;
            };
            if (lacksWhatTheOtherDeclares(declaredA, canonicalA, declaredB)) {
                addEntry(report,
                         Report::Code::JointListIncompleteInSource,
                         field,
                         "list lacks a joint its rows name in the source; reconstructed");
            }
            if (lacksWhatTheOtherDeclares(declaredB, canonicalB, declaredA)) {
                addEntry(report, Report::Code::JointListLacksNamedJoint, field, "list lacks a joint its rows name");
            }
        }
    }
    // Zero-pad-tolerant: a source with no blend shapes may omit this array
    // while the round-trip emits the canonical all-zero LOD counts.
    cmpCountsZeroPadded(report, "getBlendShapeChannelLODs()", a.getBlendShapeChannelLODs(), b.getBlendShapeChannelLODs());
    cmpBlendShapeChannelRows(report, a, b);
    cmpCountsZeroPadded(report, "getAnimatedMapLODs()", a.getAnimatedMapLODs(), b.getAnimatedMapLODs());
    cmpAnimatedMapEntries(report, a, b);
}

void compareJointBehaviorMetadata(Report& report,
                                  const dna::JointBehaviorMetadataReader& a,
                                  const dna::JointBehaviorMetadataReader& b,
                                  std::uint16_t numJoints) {
    for (std::uint16_t j = 0; j < numJoints; ++j) {
        if (a.getJointTranslationRepresentation(j) != b.getJointTranslationRepresentation(j)) {
            char field[48];
            std::snprintf(field, sizeof(field), "getJointTranslationRepresentation(%u)", j);
            addEntry(report, Report::Code::ScalarMismatch, field, "enum mismatch");
        }
        if (a.getJointRotationRepresentation(j) != b.getJointRotationRepresentation(j)) {
            char field[48];
            std::snprintf(field, sizeof(field), "getJointRotationRepresentation(%u)", j);
            addEntry(report, Report::Code::ScalarMismatch, field, "enum mismatch");
        }
        if (a.getJointScaleRepresentation(j) != b.getJointScaleRepresentation(j)) {
            char field[48];
            std::snprintf(field, sizeof(field), "getJointScaleRepresentation(%u)", j);
            addEntry(report, Report::Code::ScalarMismatch, field, "enum mismatch");
        }
    }
}

void compareTwistSwingBehavior(Report& report, const dna::TwistSwingBehaviorReader& a, const dna::TwistSwingBehaviorReader& b) {
    const std::uint16_t twistN = cmpCount(report, "getTwistCount()", a.getTwistCount(), b.getTwistCount());
    for (std::uint16_t i = 0; i < twistN; ++i) {
        if (a.getTwistSetupTwistAxis(i) != b.getTwistSetupTwistAxis(i)) {
            char field[48];
            std::snprintf(field, sizeof(field), "getTwistSetupTwistAxis(%u)", i);
            addEntry(report, Report::Code::ScalarMismatch, field, "enum mismatch");
        }
        char field[64];
        std::snprintf(field, sizeof(field), "getTwistBlendWeights(%u)", i);
        cmpArray(report, field, a.getTwistBlendWeights(i), b.getTwistBlendWeights(i));
        std::snprintf(field, sizeof(field), "getTwistOutputJointIndices(%u)", i);
        cmpArray(report, field, a.getTwistOutputJointIndices(i), b.getTwistOutputJointIndices(i));
        std::snprintf(field, sizeof(field), "getTwistInputControlIndices(%u)", i);
        cmpArray(report, field, a.getTwistInputControlIndices(i), b.getTwistInputControlIndices(i));
    }
    const std::uint16_t swingN = cmpCount(report, "getSwingCount()", a.getSwingCount(), b.getSwingCount());
    for (std::uint16_t i = 0; i < swingN; ++i) {
        if (a.getSwingSetupTwistAxis(i) != b.getSwingSetupTwistAxis(i)) {
            char field[48];
            std::snprintf(field, sizeof(field), "getSwingSetupTwistAxis(%u)", i);
            addEntry(report, Report::Code::ScalarMismatch, field, "enum mismatch");
        }
        char field[64];
        std::snprintf(field, sizeof(field), "getSwingBlendWeights(%u)", i);
        cmpArray(report, field, a.getSwingBlendWeights(i), b.getSwingBlendWeights(i));
        std::snprintf(field, sizeof(field), "getSwingOutputJointIndices(%u)", i);
        cmpArray(report, field, a.getSwingOutputJointIndices(i), b.getSwingOutputJointIndices(i));
        std::snprintf(field, sizeof(field), "getSwingInputControlIndices(%u)", i);
        cmpArray(report, field, a.getSwingInputControlIndices(i), b.getSwingInputControlIndices(i));
    }
}

// One listing of a sparse (index -> value) array.
struct SparseEntry {
    std::uint16_t index;
    float value;
};

static bool indexBefore(const SparseEntry& l, const SparseEntry& r) {
    return l.index < r.index;
}

// The listings of a sparse array in index order: a repeated index is one
// span, a lookup a binary search.
static pma::Vector<SparseEntry> sparseEntriesByIndex(av::ConstArrayView<std::uint16_t> indices,
                                                     av::ConstArrayView<float> values,
                                                     const pma::PolyAllocator<char>& alloc) {
    pma::Vector<SparseEntry> entries{alloc};
    entries.reserve(indices.size());
    for (std::size_t k = 0; k < indices.size(); ++k) {
        entries.push_back(SparseEntry{indices[k], values[k]});
    }
    std::sort(entries.begin(), entries.end(), indexBefore);
    return entries;
}

// The legacy reader derives a pose's joint outputs from the rows its output
// control drives with a non-zero value, so a re-encoded rotation row that
// lands a hair off zero adds or drops an entry, and lists an output once per
// pose control driving it, every listing holding the one value. Compared as
// (index -> value) sets, an absent entry reading 0: byte-exact is a match;
// otherwise every entry is byte-exact except a Quaternion-flagged joint's
// three rotation slots, whose triples must name the same rotation within the
// re-encoding tolerance - Reencoded; anything else - a side whose index and
// value arrays are not parallel, or one listing an index under two values,
// included - is Content.
static void cmpSparseReencoded(Report& report,
                               const char* where,
                               av::ConstArrayView<std::uint16_t> indicesA,
                               av::ConstArrayView<float> valuesA,
                               av::ConstArrayView<std::uint16_t> indicesB,
                               av::ConstArrayView<float> valuesB,
                               const dna::Reader& flags) {
    if (memcmpEq(indicesA, indicesB) && memcmpEq(valuesA, valuesB)) {
        return;
    }
    if (indicesA.size() != valuesA.size() || indicesB.size() != valuesB.size()) {
        addEntry(report, Report::Code::ArrayMismatch, where, "array mismatch");
        return;
    }
    using Entries = pma::Vector<SparseEntry>;
    const pma::PolyAllocator<char> alloc{ReportAccess::memoryResource(report)};
    const Entries entriesA = sparseEntriesByIndex(indicesA, valuesA, alloc);
    const Entries entriesB = sparseEntriesByIndex(indicesB, valuesB, alloc);
    const auto holdsTwoValues = [](const Entries& entries) {
        for (std::size_t k = 1; k < entries.size(); ++k) {
            if (entries[k].index == entries[k - 1u].index && !sameBits(entries[k].value, entries[k - 1u].value)) {
                return true;
            }
        }
        return false;
    };
    if (holdsTwoValues(entriesA) || holdsTwoValues(entriesB)) {
        addEntry(report, Report::Code::IndexRepeatedUnderTwoValues, where, "index repeated under two values");
        return;
    }
    const auto valueAt = [](const Entries& entries, std::uint16_t index) {
        const auto at = std::lower_bound(entries.begin(), entries.end(), SparseEntry{index, 0.0f}, indexBefore);
        return at != entries.end() && at->index == index ? at->value : 0.0f;
    };
    pma::Vector<std::uint16_t> rotationJoints{alloc};
    rotationJoints.reserve(entriesA.size() + entriesB.size());
    const auto judge = [&](const Entries& entries, const Entries& other) {
        for (const SparseEntry& entry : entries) {
            if (reencodedRotationSlot(flags, entry.index)) {
                rotationJoints.push_back(static_cast<std::uint16_t>(entry.index / 9u));
                continue;
            }
            if (!sameBits(entry.value, valueAt(other, entry.index))) {
                return false;
            }
        }
        return true;
    };
    if (!judge(entriesA, entriesB) || !judge(entriesB, entriesA)) {
        addEntry(report, Report::Code::ArrayMismatch, where, "array mismatch");
        return;
    }
    std::sort(rotationJoints.begin(), rotationJoints.end());
    rotationJoints.erase(std::unique(rotationJoints.begin(), rotationJoints.end()), rotationJoints.end());
    bool tolerated = false;
    for (const auto joint : rotationJoints) {
        float ea[3];
        float eb[3];
        bool same = true;
        for (std::uint16_t k = 0; k < 3u; ++k) {
            const auto index = static_cast<std::uint16_t>(joint * 9u + 3u + k);
            ea[k] = valueAt(entriesA, index);
            eb[k] = valueAt(entriesB, index);
            same = same && sameBits(ea[k], eb[k]);
        }
        if (same) {
            continue;
        }
        if (!sameRotationWithinTolerance(flags,
                                         dna::Vector3{ea[0], ea[1], ea[2]},
                                         dna::Vector3{eb[0], eb[1], eb[2]},
                                         RotationKind::Delta)) {
            addEntry(report, Report::Code::ArrayMismatch, where, "array mismatch");
            return;
        }
        tolerated = true;
    }
    if (tolerated) {
        addEntry(report,
                 Report::Code::RotationsEqualWithinTolerance,
                 where,
                 "re-encoded rotation outputs name the same rotations within tolerance");
    }
}

void compareRBFBehavior(Report& report,
                        const dna::RBFBehaviorReader& a,
                        const dna::RBFBehaviorReader& b,
                        std::uint16_t numLODs,
                        const dna::Reader& flags) {
    const std::uint16_t poseN = cmpCount(report, "getRBFPoseCount()", a.getRBFPoseCount(), b.getRBFPoseCount());
    for (std::uint16_t i = 0; i < poseN; ++i) {
        char field[96];
        std::snprintf(field, sizeof(field), "getRBFPoseName(%u)", i);
        if (a.getRBFPoseName(i) != b.getRBFPoseName(i)) {
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
        std::snprintf(field, sizeof(field), "getRBFPoseScale(%u)", i);
        if (a.getRBFPoseScale(i) != b.getRBFPoseScale(i)) {
            addEntry(report,
                     Report::Code::ScalarMismatch,
                     field,
                     scalarDetail<float>(a.getRBFPoseScale(i), b.getRBFPoseScale(i)));
        }
        std::snprintf(field, sizeof(field), "getRBFPoseInputControlIndices(%u)", i);
        cmpArray(report, field, a.getRBFPoseInputControlIndices(i), b.getRBFPoseInputControlIndices(i));
        std::snprintf(field, sizeof(field), "getRBFPoseOutputControlIndices(%u)", i);
        cmpArray(report, field, a.getRBFPoseOutputControlIndices(i), b.getRBFPoseOutputControlIndices(i));
        std::snprintf(field, sizeof(field), "getRBFPoseOutputControlWeights(%u)", i);
        cmpArray(report, field, a.getRBFPoseOutputControlWeights(i), b.getRBFPoseOutputControlWeights(i));
        std::snprintf(field, sizeof(field), "getRBFPoseJointOutputIndices(%u) / getRBFPoseJointOutputValues(%u)", i, i);
        cmpSparseReencoded(report,
                           field,
                           a.getRBFPoseJointOutputIndices(i),
                           a.getRBFPoseJointOutputValues(i),
                           b.getRBFPoseJointOutputIndices(i),
                           b.getRBFPoseJointOutputValues(i),
                           flags);
        // Derived by the legacy reader from the blend-shape channel rows in
        // row order, which holds no order across channels: a set.
        std::snprintf(field, sizeof(field), "getRBFPoseBlendShapeChannelOutputIndices(%u)", i);
        cmpIndexSet(report, field, a.getRBFPoseBlendShapeChannelOutputIndices(i), b.getRBFPoseBlendShapeChannelOutputIndices(i));
        std::snprintf(field, sizeof(field), "getRBFPoseAnimatedMapOutputIndices(%u)", i);
        cmpArray(report, field, a.getRBFPoseAnimatedMapOutputIndices(i), b.getRBFPoseAnimatedMapOutputIndices(i));
    }
    const std::uint16_t poseCtlN =
        cmpCount(report, "getRBFPoseControlCount()", a.getRBFPoseControlCount(), b.getRBFPoseControlCount());
    for (std::uint16_t i = 0; i < poseCtlN; ++i) {
        char field[64];
        std::snprintf(field, sizeof(field), "getRBFPoseControlName(%u)", i);
        if (a.getRBFPoseControlName(i) != b.getRBFPoseControlName(i)) {
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
    }
    const std::uint16_t solverN = cmpCount(report, "getRBFSolverCount()", a.getRBFSolverCount(), b.getRBFSolverCount());
    for (std::uint16_t lod = 0; lod < numLODs; ++lod) {
        char field[64];
        std::snprintf(field, sizeof(field), "getRBFSolverIndicesForLOD(lod=%u)", lod);
        cmpArray(report, field, a.getRBFSolverIndicesForLOD(lod), b.getRBFSolverIndicesForLOD(lod));
    }
    for (std::uint16_t i = 0; i < solverN; ++i) {
        char field[128];
        std::snprintf(field, sizeof(field), "getRBFSolverName(%u)", i);
        if (a.getRBFSolverName(i) != b.getRBFSolverName(i)) {
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
        std::snprintf(field, sizeof(field), "getRBFSolverRawControlIndices(%u)", i);
        cmpArray(report, field, a.getRBFSolverRawControlIndices(i), b.getRBFSolverRawControlIndices(i));
        std::snprintf(field, sizeof(field), "getRBFSolverPoseIndices(%u)", i);
        cmpArray(report, field, a.getRBFSolverPoseIndices(i), b.getRBFSolverPoseIndices(i));
        std::snprintf(field, sizeof(field), "getRBFSolverRawControlValues(%u)", i);
        cmpArray(report, field, a.getRBFSolverRawControlValues(i), b.getRBFSolverRawControlValues(i));
        if (a.getRBFSolverType(i) != b.getRBFSolverType(i) ||
            a.getRBFSolverAutomaticRadius(i) != b.getRBFSolverAutomaticRadius(i) ||
            a.getRBFSolverDistanceMethod(i) != b.getRBFSolverDistanceMethod(i) ||
            a.getRBFSolverNormalizeMethod(i) != b.getRBFSolverNormalizeMethod(i) ||
            a.getRBFSolverFunctionType(i) != b.getRBFSolverFunctionType(i) ||
            a.getRBFSolverTwistAxis(i) != b.getRBFSolverTwistAxis(i)) {
            std::snprintf(
                field,
                sizeof(field),
                "getRBFSolverType / AutomaticRadius / DistanceMethod / NormalizeMethod / FunctionType / TwistAxis(solver=%u)",
                i);
            addEntry(report, Report::Code::TupleMismatch, field, "tuple mismatch");
        }
        if (a.getRBFSolverRadius(i) != b.getRBFSolverRadius(i) ||
            a.getRBFSolverWeightThreshold(i) != b.getRBFSolverWeightThreshold(i)) {
            std::snprintf(field, sizeof(field), "getRBFSolverRadius / getRBFSolverWeightThreshold(solver=%u)", i);
            addEntry(report, Report::Code::TupleMismatch, field, "tuple mismatch");
        }
    }
}

void compareMLBehavior(Report& report,
                       const dna::MachineLearnedBehaviorReader& a,
                       const dna::MachineLearnedBehaviorReader& b,
                       std::uint16_t numLODs,
                       std::uint16_t numMeshes) {
    const std::uint16_t ctlN = cmpCount(report, "getMLControlCount()", a.getMLControlCount(), b.getMLControlCount());
    for (std::uint16_t i = 0; i < ctlN; ++i) {
        char field[64];
        std::snprintf(field, sizeof(field), "getMLControlName(%u)", i);
        if (a.getMLControlName(i) != b.getMLControlName(i)) {
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
    }
    const std::uint16_t netN = cmpCount(report, "getNeuralNetworkCount()", a.getNeuralNetworkCount(), b.getNeuralNetworkCount());
    for (std::uint16_t lod = 0; lod < numLODs; ++lod) {
        char field[64];
        std::snprintf(field, sizeof(field), "getNeuralNetworkIndicesForLOD(lod=%u)", lod);
        // The per-LOD net list is MANDATORY in the dna format; a malformed
        // source may omit it and the converter reconstructs it on export.
        // Direction-aware: empty-source -> populated-RT is a REPAIR, the
        // inverse (or any divergence) stays Content.
        const auto na = a.getNeuralNetworkIndicesForLOD(lod);
        const auto nb = b.getNeuralNetworkIndicesForLOD(lod);
        if (na.size() == 0u && nb.size() != 0u) {
            addEntry(report,
                     Report::Code::MandatoryFieldAbsentInSource,
                     field,
                     "mandatory list absent in the source; reconstructed");
        } else {
            cmpArray(report, field, na, nb);
        }
    }
    for (std::uint16_t m = 0; m < numMeshes; ++m) {
        char field[80];
        std::snprintf(field, sizeof(field), "getMeshRegionCount(mesh=%u)", m);
        const std::uint16_t regN = cmpCount(report, field, a.getMeshRegionCount(m), b.getMeshRegionCount(m));
        for (std::uint16_t r = 0; r < regN; ++r) {
            std::snprintf(field, sizeof(field), "getMeshRegionName(mesh=%u, region=%u)", m, r);
            if (a.getMeshRegionName(m, r) != b.getMeshRegionName(m, r)) {
                addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
            }
            std::snprintf(field, sizeof(field), "getNeuralNetworkIndicesForMeshRegion(mesh=%u, region=%u)", m, r);
            cmpArray(report, field, a.getNeuralNetworkIndicesForMeshRegion(m, r), b.getNeuralNetworkIndicesForMeshRegion(m, r));
        }
    }
    for (std::uint16_t n = 0; n < netN; ++n) {
        char field[112];
        std::snprintf(field, sizeof(field), "getNeuralNetworkInputIndices(net=%u)", n);
        cmpArray(report, field, a.getNeuralNetworkInputIndices(n), b.getNeuralNetworkInputIndices(n));
        std::snprintf(field, sizeof(field), "getNeuralNetworkOutputIndices(net=%u)", n);
        cmpArray(report, field, a.getNeuralNetworkOutputIndices(n), b.getNeuralNetworkOutputIndices(n));
        std::snprintf(field, sizeof(field), "getNeuralNetworkLayerCount(net=%u)", n);
        const std::uint16_t layerN = cmpCount(report, field, a.getNeuralNetworkLayerCount(n), b.getNeuralNetworkLayerCount(n));
        for (std::uint16_t l = 0; l < layerN; ++l) {
            if (a.getNeuralNetworkLayerActivationFunction(n, l) != b.getNeuralNetworkLayerActivationFunction(n, l)) {
                std::snprintf(field, sizeof(field), "getNeuralNetworkLayerActivationFunction(net=%u, layer=%u)", n, l);
                addEntry(report, Report::Code::ScalarMismatch, field, "enum mismatch");
            }
            std::snprintf(field, sizeof(field), "getNeuralNetworkLayerActivationFunctionParameters(net=%u, layer=%u)", n, l);
            cmpArray(report,
                     field,
                     a.getNeuralNetworkLayerActivationFunctionParameters(n, l),
                     b.getNeuralNetworkLayerActivationFunctionParameters(n, l));
            std::snprintf(field, sizeof(field), "getNeuralNetworkLayerBiases(net=%u, layer=%u)", n, l);
            cmpArray(report, field, a.getNeuralNetworkLayerBiases(n, l), b.getNeuralNetworkLayerBiases(n, l));
            std::snprintf(field, sizeof(field), "getNeuralNetworkLayerWeights(net=%u, layer=%u)", n, l);
            cmpArray(report, field, a.getNeuralNetworkLayerWeights(n, l), b.getNeuralNetworkLayerWeights(n, l));
        }
    }
}

// MLJoints entries are a mapping set (entry i pairs inputIndices[i] with
// outputIndices[i]; DNA3's owner-chunk storage makes the export order
// chunk-dependent) the legacy evaluator reads in order at two places, the
// attributes laid out per each reader's own rotation type: a joint's
// rotation comes from the input of the FIRST entry naming one of its
// rotation attributes, and under the Quaternion type the scatter output
// behind an input defaults to 1 when the FIRST entry reading that input
// names a quaternion w. The same pairs reordered with both readings kept is
// Order-only; a genuine pair difference, or another reading, is Content.
void cmpMLJointsMapping(Report& report, const dna::Reader& a, const dna::MachineLearnedBehaviorExtReader& b) {
    static const char* const kWhere = "getMLJointsInputIndices()/getMLJointsOutputIndices()";
    const auto aIn = a.getMLJointsInputIndices();
    const auto aOut = a.getMLJointsOutputIndices();
    const auto bIn = b.getMLJointsInputIndices();
    const auto bOut = b.getMLJointsOutputIndices();
    if (memcmpEq(aIn, bIn) && memcmpEq(aOut, bOut)) {
        return;
    }
    const pma::PolyAllocator<char> alloc{ReportAccess::memoryResource(report)};
    // Direction-aware: the source's entries the import drops, absent from
    // the other side, are the import's loss.
    const auto roles = legacyMLControlRolesOf(a, alloc);
    std::size_t numDropped = 0;
    for (std::size_t i = 0; i < std::min(aIn.size(), aOut.size()); ++i) {
        numDropped += roles.dropped(i) ? 1u : 0u;
    }
    const bool dropsMatch = numDropped != 0u && aIn.size() == aOut.size() && bIn.size() + numDropped == aIn.size();
    if (aIn.size() != aOut.size() || bIn.size() != bOut.size() || (aIn.size() != bIn.size() && !dropsMatch)) {
        addEntry(report, Report::Code::MappingMismatch, kWhere, "mapping pair count mismatch");
        return;
    }
    using Pairs = pma::Vector<std::pair<std::uint16_t, std::uint16_t>>;
    Pairs ap(bIn.size(), std::pair<std::uint16_t, std::uint16_t>{}, alloc);
    Pairs bp(bIn.size(), std::pair<std::uint16_t, std::uint16_t>{}, alloc);
    for (std::size_t i = 0, k = 0; i < aIn.size(); ++i) {
        if (!dropsMatch || !roles.dropped(i)) {
            ap[k++] = std::make_pair(aIn[i], aOut[i]);
        }
    }
    for (std::size_t i = 0; i < bIn.size(); ++i) {
        bp[i] = std::make_pair(bIn[i], bOut[i]);
    }
    const bool sameOrder = ap == bp;
    // What the evaluator reads off the order, by subject: per joint the
    // input of its first rotation entry, per input (Quaternion type) whether
    // its first entry names a quaternion w.
    const auto orderReadings = [&alloc](const Pairs& pairs, std::uint16_t numAttributes) {
        struct Reading {
            std::uint32_t subject;
            std::size_t position;
            std::uint16_t value;
        };
        const std::uint32_t inputSubjects = 0x10000u;
        const bool quaternion = numAttributes == 10u;
        pma::Vector<Reading> readings{alloc};
        for (std::size_t i = 0; i < pairs.size(); ++i) {
            const std::uint16_t attribute = static_cast<std::uint16_t>(pairs[i].second % numAttributes);
            if (attribute >= 3u && attribute < numAttributes - 3u) {
                readings.push_back(Reading{static_cast<std::uint32_t>(pairs[i].second / numAttributes), i, pairs[i].first});
            }
            if (quaternion) {
                const std::uint16_t namesW = attribute == 6u ? std::uint16_t{1} : std::uint16_t{0};
                readings.push_back(Reading{inputSubjects + pairs[i].first, i, namesW});
            }
        }
        std::sort(readings.begin(), readings.end(), [](const Reading& l, const Reading& r) {
            return l.subject != r.subject ? l.subject < r.subject : l.position < r.position;
        });
        // One element per subject: the subject above the 16 bits of its first reading's value.
        pma::Vector<std::uint64_t> first{alloc};
        for (const auto& reading : readings) {
            if (first.empty() || (first.back() >> 16u) != reading.subject) {
                first.push_back((std::uint64_t{reading.subject} << 16u) | std::uint64_t{reading.value});
            }
        }
        return first;
    };
    const bool sameOrderReadings = orderReadings(ap, numAttrsFromRotationType(mlJointsRotationTypeOf(a))) ==
                                   orderReadings(bp, numAttrsFromRotationType(mlJointsRotationTypeOf(b)));
    std::sort(ap.begin(), ap.end());
    std::sort(bp.begin(), bp.end());
    if (ap != bp) {
        addEntry(report, Report::Code::MappingMismatch, kWhere, "mapping pairs differ");
        return;
    }
    if (dropsMatch) {
        addEntry(report,
                 Report::Code::MLJointsGroupWrittenBySeveralNetworks,
                 kWhere,
                 "the source's pairings of a joint's component group another network writes dropped");
    }
    if (sameOrder) {
        return;
    }
    if (!sameOrderReadings) {
        addEntry(report,
                 Report::Code::MappingPairsReadOtherwise,
                 kWhere,
                 "same mapping pairs, read otherwise in their order by the evaluator");
    } else {
        addEntry(report, Report::Code::ListReordered, kWhere, "same mapping pairs, different order");
    }
}

// MLP parameters: [net] alone means every layer computes all its rows at
// every LOD; [net, rows(layer0, lod0..), ..., rows(lastLayer, lod0..)] spells
// the per-layer per-LOD row counts out (the runtime's prefix semantics; fewer
// than numLayers x the reader's OWN numLODs entries fall back to the full
// counts). Each side is decoded at its own LOD stride; only the LODs both
// readers carry are compared, and row counts at a LOD where neither side
// runs the op are dead parameters. Equal effective counts under a different
// spelling is Repr; anything else Content.
void cmpMLPParameters(Report& report,
                      const char* where,
                      const dna::MachineLearnedBehaviorExtReader& a,
                      const dna::MachineLearnedBehaviorExtReader& b,
                      const dna::MachineLearnedBehaviorReader& netA,
                      const dna::MachineLearnedBehaviorReader& netB,
                      std::uint16_t mlType,
                      std::uint16_t opSet,
                      std::uint16_t op,
                      std::uint16_t numLODsA,
                      std::uint16_t numLODsB) {
    const std::uint16_t numLODs = minCount(numLODsA, numLODsB);
    const auto pa = a.getMLOperationParameters(mlType, opSet, op);
    const auto pb = b.getMLOperationParameters(mlType, opSet, op);
    if (memcmpEq(pa, pb)) {
        return;
    }
    if (pa.size() == 0u || pb.size() == 0u || pa[0] != pb[0] || pa[0] >= netA.getNeuralNetworkCount() ||
        pa[0] >= netB.getNeuralNetworkCount()) {
        addEntry(report, Report::Code::ArrayMismatch, where, "array mismatch");
        return;
    }
    const pma::PolyAllocator<char> alloc{ReportAccess::memoryResource(report)};
    auto runsAt = [&](const dna::MachineLearnedBehaviorExtReader& reader, std::uint16_t lod) {
        const auto ops = reader.getMLOperationIndicesForLOD(mlType, opSet, lod);
        return std::find(ops.begin(), ops.end(), op) != ops.end();
    };
    auto effectiveRows =
        [&](av::ConstArrayView<std::uint32_t> params, const dna::MachineLearnedBehaviorReader& nets, std::uint16_t stride) {
            const auto net = static_cast<std::uint16_t>(params[0]);
            const std::uint16_t numLayers = nets.getNeuralNetworkLayerCount(net);
            const std::size_t span = static_cast<std::size_t>(numLayers) * static_cast<std::size_t>(stride);
            const bool explicitRows = params.size() - 1u >= span;
            pma::Vector<std::uint32_t> rows{alloc};
            rows.reserve(static_cast<std::size_t>(numLayers) * static_cast<std::size_t>(numLODs));
            for (std::uint16_t l = 0; l < numLayers; ++l) {
                const auto full = static_cast<std::uint32_t>(nets.getNeuralNetworkLayerBiases(net, l).size());
                for (std::uint16_t lod = 0; lod < numLODs; ++lod) {
                    if (!runsAt(a, lod) && !runsAt(b, lod)) {
                        continue;
                    }
                    rows.push_back(explicitRows ? params[1u + static_cast<std::size_t>(l) * stride + lod] : full);
                }
            }
            return rows;
        };
    if (effectiveRows(pa, netA, numLODsA) == effectiveRows(pb, netB, numLODsB)) {
        addEntry(report,
                 Report::Code::MLPRowCountsSpelledDifferently,
                 where,
                 "MLP row counts spelled differently, same effective per-layer per-LOD rows");
        return;
    }
    addEntry(report, Report::Code::ArrayMismatch, where, "array mismatch");
}

void compareMLBehaviorExt(Report& report,
                          const dna::Reader& a,
                          const dna::MachineLearnedBehaviorExtReader& b,
                          const dna::MachineLearnedBehaviorReader& netA,
                          const dna::MachineLearnedBehaviorReader& netB,
                          const dna::DescriptorReader& rigB,
                          std::uint16_t numLODsA,
                          std::uint16_t numLODsB) {
    const std::uint16_t numLODs = minCount(numLODsA, numLODsB);
    const std::uint16_t typeN = cmpCount(report, "getMLTypeCount()", a.getMLTypeCount(), b.getMLTypeCount());
    for (std::uint16_t t = 0; t < typeN; ++t) {
        char field[112];
        std::snprintf(field, sizeof(field), "getMLOperationSetCount(type=%u)", t);
        const std::uint16_t opSetN = cmpCount(report, field, a.getMLOperationSetCount(t), b.getMLOperationSetCount(t));
        for (std::uint16_t s = 0; s < opSetN; ++s) {
            for (std::uint16_t lod = 0; lod < numLODs; ++lod) {
                std::snprintf(field, sizeof(field), "getMLOperationIndicesForLOD(type=%u, opSet=%u, lod=%u)", t, s, lod);
                cmpArray(report, field, a.getMLOperationIndicesForLOD(t, s, lod), b.getMLOperationIndicesForLOD(t, s, lod));
            }
            std::snprintf(field, sizeof(field), "getMLOperationCount(type=%u, opSet=%u)", t, s);
            const std::uint16_t opN = cmpCount(report, field, a.getMLOperationCount(t, s), b.getMLOperationCount(t, s));
            for (std::uint16_t o = 0; o < opN; ++o) {
                if (a.getMLOperationType(t, s, o) != b.getMLOperationType(t, s, o)) {
                    std::snprintf(field, sizeof(field), "getMLOperationType(type=%u, opSet=%u, op=%u)", t, s, o);
                    addEntry(report, Report::Code::ScalarMismatch, field, "enum mismatch");
                }
                std::snprintf(field, sizeof(field), "getMLOperationParameters(type=%u, opSet=%u, op=%u)", t, s, o);
                if (a.getMLOperationType(t, s, o) == dna::MachineLearnedBehaviorOperationType::MLP &&
                    b.getMLOperationType(t, s, o) == dna::MachineLearnedBehaviorOperationType::MLP) {
                    cmpMLPParameters(report, field, a, b, netA, netB, t, s, o, numLODsA, numLODsB);
                } else {
                    cmpArray(report, field, a.getMLOperationParameters(t, s, o), b.getMLOperationParameters(t, s, o));
                }
                std::snprintf(field,
                              sizeof(field),
                              "getMLOperationDependencyOperationSetIndices(type=%u, opSet=%u, op=%u)",
                              t,
                              s,
                              o);
                cmpArray(report,
                         field,
                         a.getMLOperationDependencyOperationSetIndices(t, s, o),
                         b.getMLOperationDependencyOperationSetIndices(t, s, o));
                std::snprintf(field,
                              sizeof(field),
                              "getMLOperationDependencyOperationIndices(type=%u, opSet=%u, op=%u)",
                              t,
                              s,
                              o);
                cmpArray(report,
                         field,
                         a.getMLOperationDependencyOperationIndices(t, s, o),
                         b.getMLOperationDependencyOperationIndices(t, s, o));
            }
        }
    }
    cmpMLJointsMapping(report, a, b);
    // The convention parameter keys are MANDATORY; semantically a
    // key -> value map. Identical arrays match. Otherwise both sides must be
    // well-formed maps (parallel arrays, no repeated key): a source whose
    // every key the round-trip carries with the same value is either the
    // same map in another order (match) or a strict SUBSET repaired from a
    // malformed source (Repair); anything else, including a repeated key on
    // either side, is Content. A source missing any of the seven coordinate
    // system / rotation sign / rotation sequence keys carries an inert
    // convention - the legacy evaluator ignores an incomplete set and reads
    // the module in the rig's own - so the round trip's values for those
    // seven keys are a Repair, not Content, PROVIDED they are the round
    // trip's own descriptor convention (a complete set the evaluator applies
    // that differs from it changes the evaluation: Content). An added type
    // key at a value the format does not define is authored, not
    // reconstructed: Content. At a defined value it is a Repair when the
    // round trip's module has no entries for it to lay out and Content when
    // it has: the joint filter's attribute stride over the entries is the
    // sum of the type keys PRESENT, so a key's presence alone moves every
    // entry to another joint, and the evaluator reads an absent rotation
    // type key as its configured rotation type in the joints layout and as
    // Euler in the scatter defaults while a present key overrides both. The
    // type keys' verdict outranks the convention's; added keys and the inert
    // rewrite are independent divergences, each reported, and a completion
    // that is not the rig's own is one Content verdict over the whole
    // convention.
    {
        const auto ka = a.getMLJointsParameterKeys();
        const auto va = a.getMLJointsParameterValues();
        const auto kb = b.getMLJointsParameterKeys();
        const auto vb = b.getMLJointsParameterValues();
        if (memcmpEq(ka, kb) && memcmpEq(va, vb)) {
            return;
        }
        auto repeatsKey = [](av::ConstArrayView<std::uint16_t> keys) {
            for (std::size_t j = 0; j < keys.size(); ++j) {
                if (std::find(keys.begin(), keys.begin() + j, keys[j]) != keys.begin() + j) {
                    return true;
                }
            }
            return false;
        };
        const std::uint16_t conventionKeys[] = {
            static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointCoordinateSystemAxisX),
            static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointCoordinateSystemAxisY),
            static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointCoordinateSystemAxisZ),
            static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointRotationSignAxisX),
            static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointRotationSignAxisY),
            static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointRotationSignAxisZ),
            static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointRotationSequence)};
        const std::size_t pairedSourceKeys = ka.size() < va.size() ? ka.size() : va.size();
        bool sourceConventionComplete = true;
        for (const auto key : conventionKeys) {
            sourceConventionComplete = sourceConventionComplete &&
                                       std::find(ka.begin(), ka.begin() + pairedSourceKeys, key) != ka.begin() + pairedSourceKeys;
        }
        auto isConventionKey = [&](std::uint16_t key) {
            return std::find(std::begin(conventionKeys), std::end(conventionKeys), key) != std::end(conventionKeys);
        };
        // A sign key reads as 1 = positive, anything else negative.
        auto isSignKey = [&](std::uint16_t key) { return key >= conventionKeys[3] && key <= conventionKeys[5]; };
        // The round trip's own convention, as the legacy keys spell it.
        const tdm::coord_sys rigCoords = rigB.getCoordinateSystem();
        const tdm::rot_sign rigSigns = rigB.getRotationSign();
        const std::uint16_t rigConvention[] = {static_cast<std::uint16_t>(rigCoords.x),
                                               static_cast<std::uint16_t>(rigCoords.y),
                                               static_cast<std::uint16_t>(rigCoords.z),
                                               rigSigns.x == tdm::rot_dir::positive ? std::uint16_t{1} : std::uint16_t{0},
                                               rigSigns.y == tdm::rot_dir::positive ? std::uint16_t{1} : std::uint16_t{0},
                                               rigSigns.z == tdm::rot_dir::positive ? std::uint16_t{1} : std::uint16_t{0},
                                               static_cast<std::uint16_t>(rigB.getRotationSequence())};
        auto isRigsOwn = [&](std::uint16_t key, std::uint16_t value) {
            for (std::size_t c = 0; c < 7u; ++c) {
                if (conventionKeys[c] == key) {
                    return isSignKey(key) ? (value == 1u) == (rigConvention[c] == 1u) : value == rigConvention[c];
                }
            }
            return false;
        };
        bool subset =
            ka.size() <= kb.size() && ka.size() == va.size() && kb.size() == vb.size() && !repeatsKey(ka) && !repeatsKey(kb);
        bool inertValueChanged = false;
        for (std::size_t i = 0; subset && i < ka.size(); ++i) {
            bool matched = false;
            for (std::size_t j = 0; j < kb.size(); ++j) {
                if (kb[j] == ka[i]) {
                    matched = isSignKey(ka[i]) ? (vb[j] == 1u) == (va[i] == 1u) : vb[j] == va[i];
                    if (!matched && !sourceConventionComplete && isConventionKey(ka[i]) && isRigsOwn(kb[j], vb[j])) {
                        matched = true;
                        inertValueChanged = true;
                    }
                    break;
                }
            }
            subset = matched;
        }
        // Once the round trip's seven keys are complete the evaluator applies
        // every one of them - the ones kept from the inert source included -
        // so for an incomplete source each convention value the round trip
        // carries must be the rig's own.
        bool completionIsRigsOwn = true;
        if (subset && !sourceConventionComplete) {
            const std::size_t pairedRoundTripKeys = kb.size() < vb.size() ? kb.size() : vb.size();
            bool roundTripConventionComplete = true;
            for (const auto key : conventionKeys) {
                roundTripConventionComplete =
                    roundTripConventionComplete &&
                    std::find(kb.begin(), kb.begin() + pairedRoundTripKeys, key) != kb.begin() + pairedRoundTripKeys;
            }
            for (std::size_t j = 0; j < kb.size() && roundTripConventionComplete && completionIsRigsOwn; ++j) {
                if (isConventionKey(kb[j])) {
                    completionIsRigsOwn = isRigsOwn(kb[j], vb[j]);
                }
            }
        }
        const bool mlJointsEntries = minCount(b.getMLJointsInputIndices().size(), b.getMLJointsOutputIndices().size()) > 0;
        auto readsAsAbsent = [mlJointsEntries](std::uint16_t key, std::uint16_t value) {
            const bool translation =
                key == static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointTranslationType);
            const bool rotation = key == static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointRotationType);
            const bool scale = key == static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointScaleType);
            if (!translation && !rotation && !scale) {
                return true;
            }
            if (mlJointsEntries) {
                return false;
            }
            if (rotation) {
                return value == static_cast<std::uint16_t>(dna::RotationRepresentation::EulerAngles) ||
                       value == static_cast<std::uint16_t>(dna::RotationRepresentation::Quaternion);
            }
            return value == static_cast<std::uint16_t>(dna::TranslationRepresentation::Vector);
        };
        bool addedKeysReadAsAbsent = true;
        if (subset) {
            for (std::size_t j = 0; j < kb.size() && addedKeysReadAsAbsent; ++j) {
                if (std::find(ka.begin(), ka.end(), kb[j]) == ka.end()) {
                    addedKeysReadAsAbsent = readsAsAbsent(kb[j], vb[j]);
                }
            }
        }
        if (!subset) {
            addEntry(report, Report::Code::MappingMismatch, "getMLJointsParameterKeys()", "key/value map mismatch");
            return;
        }
        if (!addedKeysReadAsAbsent) {
            addEntry(report,
                     Report::Code::MLJointsTypeKeyAddedOtherThanAbsentReading,
                     "getMLJointsParameterKeys()",
                     "type key absent in the source added; not the absent key's reading");
        } else if (!completionIsRigsOwn) {
            addEntry(report,
                     Report::Code::MLJointsConventionCompletedOtherThanRigOwn,
                     "getMLJointsParameterKeys()",
                     "convention incomplete in the source; the round trip completes it with values other than the rig's own");
        } else if (ka.size() != kb.size()) {
            addEntry(report,
                     Report::Code::MandatoryFieldAbsentInSource,
                     "getMLJointsParameterKeys()",
                     "mandatory keys absent in the source; reconstructed");
        }
        if (completionIsRigsOwn && inertValueChanged) {
            addEntry(report,
                     Report::Code::MLJointsConventionIncompleteInSource,
                     "getMLJointsParameterKeys()",
                     "convention incomplete in the source, which the evaluator ignores; reconstructed as the rig's own");
        }
    }
}

// A blend-shape target is a set of (vertex index, delta) records (the import
// sorts them by index): byte-exact is a match, the same records in another
// order is Order, anything else is Content per differing getter.
static void cmpBlendShapeTarget(Report& report,
                                const dna::GeometryReader& a,
                                const dna::GeometryReader& b,
                                std::uint16_t m,
                                std::uint16_t bt) {
    const auto viA = a.getBlendShapeTargetVertexIndices(m, bt);
    const auto viB = b.getBlendShapeTargetVertexIndices(m, bt);
    const auto xA = a.getBlendShapeTargetDeltaXs(m, bt);
    const auto xB = b.getBlendShapeTargetDeltaXs(m, bt);
    const auto yA = a.getBlendShapeTargetDeltaYs(m, bt);
    const auto yB = b.getBlendShapeTargetDeltaYs(m, bt);
    const auto zA = a.getBlendShapeTargetDeltaZs(m, bt);
    const auto zB = b.getBlendShapeTargetDeltaZs(m, bt);
    if (memcmpEq(viA, viB) && memcmpEq(xA, xB) && memcmpEq(yA, yB) && memcmpEq(zA, zB)) {
        return;
    }
    const std::size_t n = viA.size();
    const bool parallel = viB.size() == n && xA.size() == n && xB.size() == n && yA.size() == n && yB.size() == n &&
                          zA.size() == n && zB.size() == n;
    if (parallel) {
        // Delta components compare by bit pattern, as memcmpEq does.
        struct Record {
            std::uint32_t index;
            std::uint32_t x;
            std::uint32_t y;
            std::uint32_t z;
        };
        const auto bits = [](float v) {
            std::uint32_t u;
            std::memcpy(&u, &v, sizeof(u));
            return u;
        };
        const auto before = [](const Record& l, const Record& r) {
            if (l.index != r.index) {
                return l.index < r.index;
            }
            if (l.x != r.x) {
                return l.x < r.x;
            }
            if (l.y != r.y) {
                return l.y < r.y;
            }
            return l.z < r.z;
        };
        const pma::PolyAllocator<char> alloc{ReportAccess::memoryResource(report)};
        pma::Vector<Record> ra(n, Record{}, alloc);
        pma::Vector<Record> rb(n, Record{}, alloc);
        for (std::size_t i = 0; i < n; ++i) {
            ra[i] = Record{viA[i], bits(xA[i]), bits(yA[i]), bits(zA[i])};
            rb[i] = Record{viB[i], bits(xB[i]), bits(yB[i]), bits(zB[i])};
        }
        std::sort(ra.begin(), ra.end(), before);
        std::sort(rb.begin(), rb.end(), before);
        if (std::memcmp(ra.data(), rb.data(), n * sizeof(Record)) == 0) {
            char field[96];
            std::snprintf(field, sizeof(field), "getBlendShapeTargetVertexIndices(mesh=%u, target=%u)", m, bt);
            addEntry(report, Report::Code::ListReordered, field, "same (vertex index, delta) records, different order");
            return;
        }
    }
    char field[96];
    std::snprintf(field, sizeof(field), "getBlendShapeTargetDeltaXs(mesh=%u, target=%u)", m, bt);
    cmpArray(report, field, xA, xB);
    std::snprintf(field, sizeof(field), "getBlendShapeTargetDeltaYs(mesh=%u, target=%u)", m, bt);
    cmpArray(report, field, yA, yB);
    std::snprintf(field, sizeof(field), "getBlendShapeTargetDeltaZs(mesh=%u, target=%u)", m, bt);
    cmpArray(report, field, zA, zB);
    std::snprintf(field, sizeof(field), "getBlendShapeTargetVertexIndices(mesh=%u, target=%u)", m, bt);
    cmpArray(report, field, viA, viB);
}

void compareGeometry(Report& report, const dna::GeometryReader& a, const dna::GeometryReader& b, std::uint16_t numMeshes) {
    for (std::uint16_t m = 0; m < numMeshes; ++m) {
        char field[96];
        std::snprintf(field, sizeof(field), "getVertexPositionXs(mesh=%u)", m);
        cmpArray(report, field, a.getVertexPositionXs(m), b.getVertexPositionXs(m));
        std::snprintf(field, sizeof(field), "getVertexPositionYs(mesh=%u)", m);
        cmpArray(report, field, a.getVertexPositionYs(m), b.getVertexPositionYs(m));
        std::snprintf(field, sizeof(field), "getVertexPositionZs(mesh=%u)", m);
        cmpArray(report, field, a.getVertexPositionZs(m), b.getVertexPositionZs(m));
        std::snprintf(field, sizeof(field), "getVertexTextureCoordinateUs(mesh=%u)", m);
        cmpArray(report, field, a.getVertexTextureCoordinateUs(m), b.getVertexTextureCoordinateUs(m));
        std::snprintf(field, sizeof(field), "getVertexTextureCoordinateVs(mesh=%u)", m);
        cmpArray(report, field, a.getVertexTextureCoordinateVs(m), b.getVertexTextureCoordinateVs(m));
        std::snprintf(field, sizeof(field), "getVertexNormalXs(mesh=%u)", m);
        cmpArray(report, field, a.getVertexNormalXs(m), b.getVertexNormalXs(m));
        std::snprintf(field, sizeof(field), "getVertexNormalYs(mesh=%u)", m);
        cmpArray(report, field, a.getVertexNormalYs(m), b.getVertexNormalYs(m));
        std::snprintf(field, sizeof(field), "getVertexNormalZs(mesh=%u)", m);
        cmpArray(report, field, a.getVertexNormalZs(m), b.getVertexNormalZs(m));
        std::snprintf(field, sizeof(field), "getVertexLayoutPositionIndices(mesh=%u)", m);
        cmpArray(report, field, a.getVertexLayoutPositionIndices(m), b.getVertexLayoutPositionIndices(m));
        std::snprintf(field, sizeof(field), "getVertexLayoutTextureCoordinateIndices(mesh=%u)", m);
        cmpArray(report, field, a.getVertexLayoutTextureCoordinateIndices(m), b.getVertexLayoutTextureCoordinateIndices(m));
        std::snprintf(field, sizeof(field), "getVertexLayoutNormalIndices(mesh=%u)", m);
        cmpArray(report, field, a.getVertexLayoutNormalIndices(m), b.getVertexLayoutNormalIndices(m));
        std::snprintf(field, sizeof(field), "getFaceCount(mesh=%u)", m);
        const std::uint32_t faceN = cmpCount(report, field, a.getFaceCount(m), b.getFaceCount(m));
        for (std::uint32_t f = 0; f < faceN; ++f) {
            std::snprintf(field, sizeof(field), "getFaceVertexLayoutIndices(mesh=%u, face=%u)", m, f);
            cmpArray(report, field, a.getFaceVertexLayoutIndices(m, f), b.getFaceVertexLayoutIndices(m, f));
        }
        if (a.getMaximumInfluencePerVertex(m) != b.getMaximumInfluencePerVertex(m)) {
            std::snprintf(field, sizeof(field), "getMaximumInfluencePerVertex(mesh=%u)", m);
            // Direction-aware: the source's cap below its widest vertex, the
            // round trip's raised to it, is the import's repair.
            const std::uint32_t raised = storedInfluenceCap(a.getMaximumInfluencePerVertex(m),
                                                            widestInfluenceSpanOf(a, m, numVerticesOf(a, m).numVertices));
            if (b.getMaximumInfluencePerVertex(m) == raised) {
                addEntry(report,
                         Report::Code::MeshSkinInfluencesPastMaximum,
                         field,
                         scalarDetail<int>(a.getMaximumInfluencePerVertex(m), b.getMaximumInfluencePerVertex(m)));
            } else {
                addEntry(report,
                         Report::Code::ScalarMismatch,
                         field,
                         scalarDetail<int>(a.getMaximumInfluencePerVertex(m), b.getMaximumInfluencePerVertex(m)));
            }
        }
        std::snprintf(field, sizeof(field), "getSkinWeightsCount(mesh=%u)", m);
        const std::uint32_t skinN = cmpCount(report, field, a.getSkinWeightsCount(m), b.getSkinWeightsCount(m));
        for (std::uint32_t v = 0; v < skinN; ++v) {
            std::snprintf(field, sizeof(field), "getSkinWeightsValues(mesh=%u, vertex=%u)", m, v);
            cmpArray(report, field, a.getSkinWeightsValues(m, v), b.getSkinWeightsValues(m, v));
            std::snprintf(field, sizeof(field), "getSkinWeightsJointIndices(mesh=%u, vertex=%u)", m, v);
            cmpArray(report, field, a.getSkinWeightsJointIndices(m, v), b.getSkinWeightsJointIndices(m, v));
        }
        std::snprintf(field, sizeof(field), "getBlendShapeTargetCount(mesh=%u)", m);
        const std::uint16_t btN = cmpCount(report, field, a.getBlendShapeTargetCount(m), b.getBlendShapeTargetCount(m));
        for (std::uint16_t bt = 0; bt < btN; ++bt) {
            if (a.getBlendShapeChannelIndex(m, bt) != b.getBlendShapeChannelIndex(m, bt)) {
                std::snprintf(field, sizeof(field), "getBlendShapeChannelIndex(mesh=%u, target=%u)", m, bt);
                addEntry(report, Report::Code::ScalarMismatch, field, "channel index mismatch");
            }
            cmpBlendShapeTarget(report, a, b, m, bt);
        }
    }
}

void compareRDFDescriptor(Report& report, const rdf::DescriptorReader& a, const rdf::DescriptorReader& b) {
    if (a.getTranslationUnit() != b.getTranslationUnit()) {
        addEntry(report, Report::Code::ScalarMismatch, "getTranslationUnit()", "enum mismatch");
    }
    if (a.getRotationUnit() != b.getRotationUnit()) {
        addEntry(report, Report::Code::ScalarMismatch, "getRotationUnit()", "enum mismatch");
    }
    const auto csA = a.getCoordinateSystem();
    const auto csB = b.getCoordinateSystem();
    if (csA.xAxis != csB.xAxis || csA.yAxis != csB.yAxis || csA.zAxis != csB.zAxis) {
        addEntry(report, Report::Code::TupleMismatch, "getCoordinateSystem()", "axis-triple mismatch");
    }
    if (a.getRotationSequence() != b.getRotationSequence()) {
        addEntry(report, Report::Code::ScalarMismatch, "getRotationSequence()", "enum mismatch");
    }
    if (a.getRotationSign() != b.getRotationSign()) {
        addEntry(report, Report::Code::TupleMismatch, "getRotationSign()", "sign-triple mismatch");
    }
    if (a.getFaceWindingOrder() != b.getFaceWindingOrder()) {
        addEntry(report, Report::Code::ScalarMismatch, "getFaceWindingOrder()", "enum mismatch");
    }
    if (a.getDBComplexity() != b.getDBComplexity()) {
        addEntry(report, Report::Code::StringMismatch, "getDBComplexity()", "string mismatch");
    }
    if (a.getDBName() != b.getDBName()) {
        addEntry(report, Report::Code::StringMismatch, "getDBName()", "string mismatch");
    }
}

void compareRDFJoint(Report& report, const rdf::JointReader& a, const rdf::JointReader& b) {
    const std::uint16_t jointN = cmpCount(report, "getJointCount()", a.getJointCount(), b.getJointCount());
    for (std::uint16_t j = 0; j < jointN; ++j) {
        if (a.getJointName(j) != b.getJointName(j)) {
            char field[32];
            std::snprintf(field, sizeof(field), "getJointName(%u)", j);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
        if (a.getJointRadius(j) != b.getJointRadius(j)) {
            char field[32];
            std::snprintf(field, sizeof(field), "getJointRadius(%u)", j);
            addEntry(report, Report::Code::ScalarMismatch, field, scalarDetail<float>(a.getJointRadius(j), b.getJointRadius(j)));
        }
        const auto ca = a.getJointColor(j);
        const auto cb = b.getJointColor(j);
        if (ca.x != cb.x || ca.y != cb.y || ca.z != cb.z) {
            char field[32];
            std::snprintf(field, sizeof(field), "getJointColor(%u)", j);
            addEntry(report, Report::Code::TupleMismatch, field, "color tuple mismatch");
        }
    }
    cmpArray(report, "getJointHierarchy()", a.getJointHierarchy(), b.getJointHierarchy());
}

void compareRDFControl(Report& report, const rdf::ControlReader& a, const rdf::ControlReader& b) {
    const std::uint16_t guiN = cmpCount(report, "getGUIControlCount()", a.getGUIControlCount(), b.getGUIControlCount());
    for (std::uint16_t i = 0; i < guiN; ++i) {
        if (a.getGUIControlName(i) != b.getGUIControlName(i)) {
            char field[32];
            std::snprintf(field, sizeof(field), "getGUIControlName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
        if (a.getGUIControlFromValue(i) != b.getGUIControlFromValue(i)) {
            char field[40];
            std::snprintf(field, sizeof(field), "getGUIControlFromValue(%u)", i);
            addEntry(report, Report::Code::ScalarMismatch, field, "float mismatch");
        }
        if (a.getGUIControlToValue(i) != b.getGUIControlToValue(i)) {
            char field[40];
            std::snprintf(field, sizeof(field), "getGUIControlToValue(%u)", i);
            addEntry(report, Report::Code::ScalarMismatch, field, "float mismatch");
        }
    }
    const std::uint16_t ctlN = cmpCount(report, "getControlCount()", a.getControlCount(), b.getControlCount());
    for (std::uint16_t i = 0; i < ctlN; ++i) {
        if (a.getControlName(i) != b.getControlName(i)) {
            char field[32];
            std::snprintf(field, sizeof(field), "getControlName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
        if (a.getControlType(i) != b.getControlType(i)) {
            char field[32];
            std::snprintf(field, sizeof(field), "getControlType(%u)", i);
            addEntry(report, Report::Code::ScalarMismatch, field, "enum mismatch");
        }
        if (a.getControlExportedToRig(i) != b.getControlExportedToRig(i)) {
            char field[40];
            std::snprintf(field, sizeof(field), "getControlExportedToRig(%u)", i);
            addEntry(report, Report::Code::ScalarMismatch, field, "bool mismatch");
        }
        if (a.getControlFromValue(i) != b.getControlFromValue(i) || a.getControlToValue(i) != b.getControlToValue(i)) {
            char field[64];
            std::snprintf(field, sizeof(field), "getControlFromValue / getControlToValue(%u)", i);
            addEntry(report, Report::Code::TupleMismatch, field, "tuple mismatch");
        }
    }
    // The mapping's entries compare as the legacy DNA's do.
    const pma::PolyAllocator<char> alloc{ReportAccess::memoryResource(report)};
    const auto listA = impl::rdfGUIToRawList(a, alloc);
    const auto listB = impl::rdfGUIToRawList(b, alloc);
    const auto verdict = impl::compareLegacyGUIToRawLists(listA, listB, alloc);
    if (verdict == impl::GUIToRawListVerdict::Reordered) {
        addEntry(report,
                 Report::Code::GUIToRawComponentsInterleavedDifferently,
                 "getGUIToRawInputIndex / OutputIndex / FromValue / ToValue / SlopeValue / CutValue",
                 "same entries, each component's in order and in the same runs, the components interleaved differently");
    }
    if (verdict == impl::GUIToRawListVerdict::Same || verdict == impl::GUIToRawListVerdict::Reordered) {
        cmpBandSpellings(report, "getGUIToRawFromValue / ToValue", listA, listB);
        return;
    }
    const std::uint16_t g2rN = cmpCount(report, "getGUIToRawCount()", a.getGUIToRawCount(), b.getGUIToRawCount());
    for (std::uint16_t i = 0; i < g2rN; ++i) {
        if (a.getGUIToRawInputIndex(i) != b.getGUIToRawInputIndex(i) ||
            a.getGUIToRawOutputIndex(i) != b.getGUIToRawOutputIndex(i) ||
            a.getGUIToRawFromValue(i) != b.getGUIToRawFromValue(i) || a.getGUIToRawToValue(i) != b.getGUIToRawToValue(i) ||
            a.getGUIToRawSlopeValue(i) != b.getGUIToRawSlopeValue(i) || a.getGUIToRawCutValue(i) != b.getGUIToRawCutValue(i)) {
            char field[128];
            std::snprintf(field,
                          sizeof(field),
                          "getGUIToRawInputIndex / OutputIndex / FromValue / ToValue / SlopeValue / CutValue(%u)",
                          i);
            addEntry(report, Report::Code::TupleMismatch, field, "tuple mismatch");
        }
    }
}

void compareRDFLOD(Report& report, const rdf::LODReader& a, const rdf::LODReader& b) {
    const std::uint16_t lodN = cmpCount(report, "getLODCount()", a.getLODCount(), b.getLODCount());
    // Membership lists compare as multisets (round-trip canonicalizes to
    // ascending order -> Order, not Content). The import reads no per-LOD
    // bs-channel listing, so any other membership is Coverage, not excluded.
    for (std::uint16_t lod = 0; lod < lodN; ++lod) {
        char field[56];
        std::snprintf(field, sizeof(field), "getLODPSDNetIndices(lod=%u)", lod);
        cmpIndexSet(report, field, a.getLODPSDNetIndices(lod), b.getLODPSDNetIndices(lod));
        std::snprintf(field, sizeof(field), "getLODJointIndices(lod=%u)", lod);
        cmpIndexSet(report, field, a.getLODJointIndices(lod), b.getLODJointIndices(lod));
        std::snprintf(field, sizeof(field), "getLODAnimatedMapChannelIndices(lod=%u)", lod);
        cmpIndexSet(report, field, a.getLODAnimatedMapChannelIndices(lod), b.getLODAnimatedMapChannelIndices(lod));
        std::snprintf(field, sizeof(field), "getLODMeshIndices(lod=%u)", lod);
        cmpIndexSet(report, field, a.getLODMeshIndices(lod), b.getLODMeshIndices(lod));

        const auto bsa = a.getLODBlendShapeChannelIndices(lod);
        const auto bsb = b.getLODBlendShapeChannelIndices(lod);
        if (!memcmpEq(bsa, bsb)) {
            std::snprintf(field, sizeof(field), "getLODBlendShapeChannelIndices(lod=%u)", lod);
            const Report::Code code = sameIndexSet(bsa, bsb, pma::PolyAllocator<char>{ReportAccess::memoryResource(report)})
                                          ? Report::Code::ListReordered
                                          : Report::Code::BlendShapeChannelLODListingNotRoundTripped;
            addEntry(report, code, field, "per-LOD bs-channel mapping not round-tripped (known gap)");
        }
    }
}

void compareRDFMesh(Report& report, const rdf::MeshReader& a, const rdf::MeshReader& b) {
    const std::uint16_t meshN = cmpCount(report, "getMeshCount()", a.getMeshCount(), b.getMeshCount());
    for (std::uint16_t m = 0; m < meshN; ++m) {
        if (a.getMeshName(m) != b.getMeshName(m)) {
            char field[32];
            std::snprintf(field, sizeof(field), "getMeshName(%u)", m);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
        if (a.getMeshShaderIndex(m) != b.getMeshShaderIndex(m) || a.getMeshExportedToRig(m) != b.getMeshExportedToRig(m) ||
            a.getMeshVertexCount(m) != b.getMeshVertexCount(m) || a.getMeshUVCount(m) != b.getMeshUVCount(m) ||
            a.getMeshFaceCount(m) != b.getMeshFaceCount(m) ||
            a.getMeshMaximumInfluencePerVertex(m) != b.getMeshMaximumInfluencePerVertex(m) ||
            a.getMeshBlendShapeChannelCount(m) != b.getMeshBlendShapeChannelCount(m)) {
            char field[160];
            std::snprintf(field,
                          sizeof(field),
                          "getMeshShaderIndex / ExportedToRig / VertexCount / UVCount / FaceCount / MaximumInfluencePerVertex / "
                          "BlendShapeChannelCount(mesh=%u)",
                          m);
            addEntry(report, Report::Code::TupleMismatch, field, "tuple mismatch");
        }
        const std::uint32_t faceN = minCount(a.getMeshFaceCount(m), b.getMeshFaceCount(m));
        for (std::uint32_t f = 0; f < faceN; ++f) {
            char field[64];
            std::snprintf(field, sizeof(field), "getMeshFaceVertexIndices(mesh=%u, face=%u)", m, f);
            cmpArray(report, field, a.getMeshFaceVertexIndices(m, f), b.getMeshFaceVertexIndices(m, f));
        }
    }
}

void compareRDFAnimatedMap(Report& report, const rdf::AnimatedMapReader& a, const rdf::AnimatedMapReader& b) {
    const std::uint16_t amN = cmpCount(report, "getAnimatedMapCount()", a.getAnimatedMapCount(), b.getAnimatedMapCount());
    for (std::uint16_t i = 0; i < amN; ++i) {
        if (a.getAnimatedMapTextureMapIndex(i) != b.getAnimatedMapTextureMapIndex(i)) {
            char field[48];
            std::snprintf(field, sizeof(field), "getAnimatedMapTextureMapIndex(%u)", i);
            addEntry(report, Report::Code::ScalarMismatch, field, "index mismatch");
        }
        char field[48];
        std::snprintf(field, sizeof(field), "getAnimatedMapTextureMaskIndices(%u)", i);
        cmpArray(report, field, a.getAnimatedMapTextureMaskIndices(i), b.getAnimatedMapTextureMaskIndices(i));
    }
}

// Whether an expression's function index addresses a pool; for every other
// type it carries no content (0 or the 0xFFFF "no function" sentinel are
// both stored).
static bool indexedFunctionType(rdf::ExpressionFunctionType type) {
    return type == rdf::ExpressionFunctionType::Split || type == rdf::ExpressionFunctionType::Subtract ||
           type == rdf::ExpressionFunctionType::Sum || type == rdf::ExpressionFunctionType::Phase;
}

static std::uint16_t functionPoolLength(const rdf::RigDefinitionReader& reader, rdf::ExpressionFunctionType type) {
    switch (type) {
    case rdf::ExpressionFunctionType::Split:
        return reader.getSplitExpressionFunctionCount();
    case rdf::ExpressionFunctionType::Subtract:
        return reader.getSubtractExpressionFunctionCount();
    case rdf::ExpressionFunctionType::Sum:
        return reader.getSumExpressionFunctionCount();
    case rdf::ExpressionFunctionType::Phase:
        return reader.getPhaseExpressionFunctionCount();
    case rdf::ExpressionFunctionType::NoOperation:
    case rdf::ExpressionFunctionType::Unspecified:
        break;
    }
    return 0u;
}

// The records expression `e` resolves to at `fa` / `fb`, Content per
// differing getter named by the resolving expression. The Sum derived views
// compare here under `sumViews`, each side through its own index, and stay
// out of the pool multiset.
static void cmpResolvedFunction(Report& report,
                                const rdf::RigDefinitionReader& a,
                                const rdf::RigDefinitionReader& b,
                                rdf::ExpressionFunctionType type,
                                std::uint16_t e,
                                std::uint16_t fa,
                                std::uint16_t fb,
                                bool sumViews) {
    char field[128];
    switch (type) {
    case rdf::ExpressionFunctionType::Split: {
        const std::uint16_t srcA = a.getSplitExpressionFunctionSourceExpressionIndex(fa);
        const std::uint16_t srcB = b.getSplitExpressionFunctionSourceExpressionIndex(fb);
        if (srcA != srcB) {
            std::snprintf(field, sizeof(field), "getSplitExpressionFunctionSourceExpressionIndex(expression=%u)", e);
            addEntry(report, Report::Code::ScalarMismatch, field, scalarDetail<int>(srcA, srcB));
        }
        std::snprintf(field, sizeof(field), "getSplitExpressionFunctionSplitMapIndices(expression=%u)", e);
        cmpArray(report, field, a.getSplitExpressionFunctionSplitMapIndices(fa), b.getSplitExpressionFunctionSplitMapIndices(fb));
        std::snprintf(field, sizeof(field), "getSplitExpressionFunctionSplitJointsIndices(expression=%u)", e);
        cmpArray(report,
                 field,
                 a.getSplitExpressionFunctionSplitJointsIndices(fa),
                 b.getSplitExpressionFunctionSplitJointsIndices(fb));
        break;
    }
    case rdf::ExpressionFunctionType::Subtract: {
        const std::uint16_t minuendA = a.getSubtractExpressionFunctionMinuendExpressionIndex(fa);
        const std::uint16_t minuendB = b.getSubtractExpressionFunctionMinuendExpressionIndex(fb);
        if (minuendA != minuendB) {
            std::snprintf(field, sizeof(field), "getSubtractExpressionFunctionMinuendExpressionIndex(expression=%u)", e);
            addEntry(report, Report::Code::ScalarMismatch, field, scalarDetail<int>(minuendA, minuendB));
        }
        const std::uint16_t subtrahendA = a.getSubtractExpressionFunctionSubtrahendExpressionIndex(fa);
        const std::uint16_t subtrahendB = b.getSubtractExpressionFunctionSubtrahendExpressionIndex(fb);
        if (subtrahendA != subtrahendB) {
            std::snprintf(field, sizeof(field), "getSubtractExpressionFunctionSubtrahendExpressionIndex(expression=%u)", e);
            addEntry(report, Report::Code::ScalarMismatch, field, scalarDetail<int>(subtrahendA, subtrahendB));
        }
        const float minuendMultiplierA = a.getSubtractExpressionFunctionMinuendMultiplier(fa);
        const float minuendMultiplierB = b.getSubtractExpressionFunctionMinuendMultiplier(fb);
        if (!sameBits(minuendMultiplierA, minuendMultiplierB)) {
            std::snprintf(field, sizeof(field), "getSubtractExpressionFunctionMinuendMultiplier(expression=%u)", e);
            addEntry(report, Report::Code::ScalarMismatch, field, scalarDetail<float>(minuendMultiplierA, minuendMultiplierB));
        }
        const float subtrahendMultiplierA = a.getSubtractExpressionFunctionSubtrahendMultiplier(fa);
        const float subtrahendMultiplierB = b.getSubtractExpressionFunctionSubtrahendMultiplier(fb);
        if (!sameBits(subtrahendMultiplierA, subtrahendMultiplierB)) {
            std::snprintf(field, sizeof(field), "getSubtractExpressionFunctionSubtrahendMultiplier(expression=%u)", e);
            addEntry(report,
                     Report::Code::ScalarMismatch,
                     field,
                     scalarDetail<float>(subtrahendMultiplierA, subtrahendMultiplierB));
        }
        break;
    }
    case rdf::ExpressionFunctionType::Sum: {
        std::snprintf(field, sizeof(field), "getSumExpressionFunctionExpressionIndices(expression=%u)", e);
        cmpArray(report, field, a.getSumExpressionFunctionExpressionIndices(fa), b.getSumExpressionFunctionExpressionIndices(fb));
        std::snprintf(field, sizeof(field), "getSumExpressionFunctionMultipliers(expression=%u)", e);
        cmpArray(report, field, a.getSumExpressionFunctionMultipliers(fa), b.getSumExpressionFunctionMultipliers(fb));
        if (!sumViews) {
            break;
        }
        std::snprintf(field, sizeof(field), "getSumExpressionFunctionExpressionIndicesWithCorrectives(expression=%u)", e);
        cmpArray(report,
                 field,
                 a.getSumExpressionFunctionExpressionIndicesWithCorrectives(fa),
                 b.getSumExpressionFunctionExpressionIndicesWithCorrectives(fb));
        std::snprintf(field, sizeof(field), "getSumExpressionFunctionMultipliersWithCorrectives(expression=%u)", e);
        cmpArray(report,
                 field,
                 a.getSumExpressionFunctionMultipliersWithCorrectives(fa),
                 b.getSumExpressionFunctionMultipliersWithCorrectives(fb));
        break;
    }
    case rdf::ExpressionFunctionType::Phase: {
        const std::uint16_t sourceA = a.getPhaseExpressionFunctionSourceExpressionIndex(fa);
        const std::uint16_t sourceB = b.getPhaseExpressionFunctionSourceExpressionIndex(fb);
        if (sourceA != sourceB) {
            std::snprintf(field, sizeof(field), "getPhaseExpressionFunctionSourceExpressionIndex(expression=%u)", e);
            addEntry(report, Report::Code::ScalarMismatch, field, scalarDetail<int>(sourceA, sourceB));
        }
        const std::uint16_t phaseA = a.getPhaseExpressionFunctionSourceExpressionPhase(fa);
        const std::uint16_t phaseB = b.getPhaseExpressionFunctionSourceExpressionPhase(fb);
        if (phaseA != phaseB) {
            std::snprintf(field, sizeof(field), "getPhaseExpressionFunctionSourceExpressionPhase(expression=%u)", e);
            addEntry(report, Report::Code::ScalarMismatch, field, scalarDetail<int>(phaseA, phaseB));
        }
        break;
    }
    case rdf::ExpressionFunctionType::NoOperation:
    case rdf::ExpressionFunctionType::Unspecified:
        break;
    }
}

// The reader builds its calculated views in a cache that indexes its tables
// by what the file states, unchecked, and asserts what a valid rig holds. A
// view is read only where the reader clears what its cache will index - a
// bound of this compare's own, never the reader's validator - and the other
// reader clears it too: a reader failing it has that view compared on
// neither side, under no entry, and the stored getters still compare.
// These are the region-derived views: the DNA joint groups and the joints an
// expression affects.
static bool regionViewsDefined(const rdf::RigDefinitionReader& reader) {
    // The cache asserts a region to group.
    const std::uint16_t regionN = reader.getRegionCount();
    if (regionN == 0u) {
        return false;
    }
    // It finds a region's DNA joint groups by the region's name: the later
    // of two regions under one name has none.
    for (std::uint16_t r = 1u; r < regionN; ++r) {
        const char* const name = reader.getRegionName(r).c_str();
        for (std::uint16_t earlier = 0u; earlier < r; ++earlier) {
            if (std::strcmp(reader.getRegionName(earlier).c_str(), name) == 0) {
                return false;
            }
        }
    }
    const std::uint16_t exprN = reader.getExpressionCount();
    for (std::uint16_t e = 0u; e < exprN; ++e) {
        // It reads the region list of a Main expression, of a Split
        // function's source and of a PSD definition's Sum operands - any
        // expression's.
        for (const std::uint16_t region : reader.getExpressionRegionIndices(e)) {
            if (region >= regionN) {
                return false;
            }
        }
        // It asserts that a Corrective expression's Split function reads a
        // Corrective with a Subtract function.
        if (reader.getExpressionType(e) == rdf::ExpressionType::Corrective &&
            reader.getExpressionFunctionType(e) == rdf::ExpressionFunctionType::Split) {
            const std::uint16_t source =
                reader.getSplitExpressionFunctionSourceExpressionIndex(reader.getExpressionFunctionIndex(e));
            if (reader.getExpressionType(source) != rdf::ExpressionType::Corrective ||
                reader.getExpressionFunctionType(source) != rdf::ExpressionFunctionType::Subtract) {
                return false;
            }
        }
    }
    // It indexes its per-expression table by the three expression indices
    // of each PSD definition.
    const std::uint16_t psdN = reader.getPSDDefinitionCount();
    for (std::uint16_t p = 0u; p < psdN; ++p) {
        if (reader.getPSDDefinitionComplexExpressionIndex(p) >= exprN ||
            reader.getPSDDefinitionTargetExpressionIndex(p) >= exprN ||
            reader.getPSDDefinitionCorrectiveExpressionIndex(p) >= exprN) {
            return false;
        }
    }
    return true;
}

// The Sum derived views: a Sum's expressions and multipliers with its
// correctives. The cache asserts that a PSD definition's complex expression
// is a Sum, and reads a Sum's multipliers at the positions of its operands.
static bool sumViewsDefined(const rdf::RigDefinitionReader& reader) {
    const std::uint16_t psdN = reader.getPSDDefinitionCount();
    for (std::uint16_t p = 0u; p < psdN; ++p) {
        if (reader.getExpressionFunctionType(reader.getPSDDefinitionComplexExpressionIndex(p)) !=
            rdf::ExpressionFunctionType::Sum) {
            return false;
        }
    }
    const std::uint16_t sumN = reader.getSumExpressionFunctionCount();
    for (std::uint16_t f = 0u; f < sumN; ++f) {
        if (reader.getSumExpressionFunctionMultipliers(f).size() < reader.getSumExpressionFunctionExpressionIndices(f).size()) {
            return false;
        }
    }
    return true;
}

void compareRDFExpression(Report& report, const rdf::RigDefinitionReader& a, const rdf::RigDefinitionReader& b) {
    const std::uint16_t exprN = cmpCount(report, "getExpressionCount()", a.getExpressionCount(), b.getExpressionCount());
    const bool regionViews = regionViewsDefined(a) && regionViewsDefined(b);
    const bool sumViews = sumViewsDefined(a) && sumViewsDefined(b);
    for (std::uint16_t e = 0; e < exprN; ++e) {
        char field[64];
        if (a.getExpressionName(e) != b.getExpressionName(e)) {
            std::snprintf(field, sizeof(field), "getExpressionName(%u)", e);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
        if (a.getExpressionType(e) != b.getExpressionType(e)) {
            std::snprintf(field, sizeof(field), "getExpressionType(%u)", e);
            addEntry(report, Report::Code::ScalarMismatch, field, "enum mismatch");
        }
        std::snprintf(field, sizeof(field), "getExpressionMeshIndices(%u)", e);
        cmpArray(report, field, a.getExpressionMeshIndices(e), b.getExpressionMeshIndices(e));
        std::snprintf(field, sizeof(field), "getExpressionMeshDeformationTypes(%u)", e);
        cmpArray(report, field, a.getExpressionMeshDeformationTypes(e), b.getExpressionMeshDeformationTypes(e));
        if (a.getExpressionPhaseCount(e) != b.getExpressionPhaseCount(e)) {
            std::snprintf(field, sizeof(field), "getExpressionPhaseCount(%u)", e);
            addEntry(report,
                     Report::Code::ScalarMismatch,
                     field,
                     scalarDetail<int>(a.getExpressionPhaseCount(e), b.getExpressionPhaseCount(e)));
        }
        if (a.getExpressionExportedToRig(e) != b.getExpressionExportedToRig(e)) {
            std::snprintf(field, sizeof(field), "getExpressionExportedToRig(%u)", e);
            addEntry(report, Report::Code::ScalarMismatch, field, "bool mismatch");
        }
        if (a.getExpressionControlIndex(e) != b.getExpressionControlIndex(e)) {
            std::snprintf(field, sizeof(field), "getExpressionControlIndex(%u)", e);
            addEntry(report,
                     Report::Code::ScalarMismatch,
                     field,
                     scalarDetail<int>(a.getExpressionControlIndex(e), b.getExpressionControlIndex(e)));
        }
        if (a.getExpressionFunctionType(e) != b.getExpressionFunctionType(e)) {
            std::snprintf(field, sizeof(field), "getExpressionFunctionType(%u)", e);
            addEntry(report, Report::Code::ScalarMismatch, field, "enum mismatch");
        }
        const auto fnType = a.getExpressionFunctionType(e);
        if (fnType == b.getExpressionFunctionType(e) && indexedFunctionType(fnType)) {
            const std::uint16_t fa = a.getExpressionFunctionIndex(e);
            const std::uint16_t fb = b.getExpressionFunctionIndex(e);
            const bool resolvesA = fa < functionPoolLength(a, fnType);
            const bool resolvesB = fb < functionPoolLength(b, fnType);
            std::snprintf(field, sizeof(field), "getExpressionFunctionIndex(%u)", e);
            if (!resolvesA || !resolvesB) {
                // Both unresolvable at the same index name the same nothing;
                // at different indices the by-value verdict stands.
                if (resolvesA != resolvesB || fa != fb) {
                    char detail[64];
                    std::snprintf(detail, sizeof(detail), "index out of range: expected=%u got=%u", fa, fb);
                    addEntry(report, Report::Code::ScalarMismatch, field, detail);
                }
            } else {
                const std::size_t before = report.length();
                cmpResolvedFunction(report, a, b, fnType, e, fa, fb, sumViews);
                if (fa != fb && report.length() == before) {
                    addEntry(report, Report::Code::FunctionRecordReindexed, field, "same function record, different index");
                }
            }
        }
        if (regionViews) {
            std::snprintf(field, sizeof(field), "getJointIndicesAffectedByExpression(%u)", e);
            cmpArray(report, field, a.getJointIndicesAffectedByExpression(e), b.getJointIndicesAffectedByExpression(e));
        }
        std::snprintf(field, sizeof(field), "getExpressionAnimatedMapIndices(%u)", e);
        cmpArray(report, field, a.getExpressionAnimatedMapIndices(e), b.getExpressionAnimatedMapIndices(e));
        // A part's listing keeps no region order per phase.
        std::snprintf(field, sizeof(field), "getExpressionRegionIndices(%u)", e);
        cmpIndexSet(report, field, a.getExpressionRegionIndices(e), b.getExpressionRegionIndices(e));
    }
}

void compareRDFPSDDefinition(Report& report, const rdf::RigDefinitionReader& a, const rdf::RigDefinitionReader& b) {
    const std::uint16_t psdN = cmpCount(report, "getPSDDefinitionCount()", a.getPSDDefinitionCount(), b.getPSDDefinitionCount());
    for (std::uint16_t p = 0; p < psdN; ++p) {
        char field[128];
        if (a.getPSDDefinitionName(p) != b.getPSDDefinitionName(p)) {
            std::snprintf(field, sizeof(field), "getPSDDefinitionName(%u)", p);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
        if (a.getPSDDefinitionLayer(p) != b.getPSDDefinitionLayer(p) ||
            a.getPSDDefinitionComplexExpressionIndex(p) != b.getPSDDefinitionComplexExpressionIndex(p) ||
            a.getPSDDefinitionTargetExpressionIndex(p) != b.getPSDDefinitionTargetExpressionIndex(p) ||
            a.getPSDDefinitionCorrectiveExpressionIndex(p) != b.getPSDDefinitionCorrectiveExpressionIndex(p)) {
            std::snprintf(field, sizeof(field), "getPSDDefinitionLayer / Complex / Target / Corrective ExpressionIndex(%u)", p);
            addEntry(report, Report::Code::TupleMismatch, field, "tuple mismatch");
        }
    }
}

void compareRDFPSDNet(Report& report, const rdf::RigDefinitionReader& a, const rdf::RigDefinitionReader& b) {
    const std::uint16_t psdN = cmpCount(report, "getPSDNetCount()", a.getPSDNetCount(), b.getPSDNetCount());
    for (std::uint16_t p = 0; p < psdN; ++p) {
        char field[96];
        if (a.getPSDNetName(p) != b.getPSDNetName(p)) {
            std::snprintf(field, sizeof(field), "getPSDNetName(%u)", p);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
        std::snprintf(field, sizeof(field), "getPSDNetInputExpressionIndices(%u)", p);
        cmpArray(report, field, a.getPSDNetInputExpressionIndices(p), b.getPSDNetInputExpressionIndices(p));
        std::snprintf(field, sizeof(field), "getPSDNetValues(%u)", p);
        cmpArray(report, field, a.getPSDNetValues(p), b.getPSDNetValues(p));
        if (a.getPSDNetOutputExpressionIndex(p) != b.getPSDNetOutputExpressionIndex(p) ||
            a.getPSDNetPSDDefinitionIndex(p) != b.getPSDNetPSDDefinitionIndex(p)) {
            std::snprintf(field, sizeof(field), "getPSDNetOutputExpressionIndex / getPSDNetPSDDefinitionIndex(%u)", p);
            addEntry(report, Report::Code::TupleMismatch, field, "tuple mismatch");
        }
    }
}

void compareRDFTwistSwing(Report& report, const rdf::RigDefinitionReader& a, const rdf::RigDefinitionReader& b) {
    const std::uint16_t twistN = cmpCount(report, "getTwistCount()", a.getTwistCount(), b.getTwistCount());
    for (std::uint16_t i = 0; i < twistN; ++i) {
        char field[48];
        std::snprintf(field, sizeof(field), "getTwistInputJointIndices(%u)", i);
        cmpArray(report, field, a.getTwistInputJointIndices(i), b.getTwistInputJointIndices(i));
        std::snprintf(field, sizeof(field), "getTwistOutputJointIndices(%u)", i);
        cmpArray(report, field, a.getTwistOutputJointIndices(i), b.getTwistOutputJointIndices(i));
    }
    const std::uint16_t swingN = cmpCount(report, "getSwingCount()", a.getSwingCount(), b.getSwingCount());
    for (std::uint16_t i = 0; i < swingN; ++i) {
        char field[48];
        std::snprintf(field, sizeof(field), "getSwingInputJointIndices(%u)", i);
        cmpArray(report, field, a.getSwingInputJointIndices(i), b.getSwingInputJointIndices(i));
        std::snprintf(field, sizeof(field), "getSwingOutputJointIndices(%u)", i);
        cmpArray(report, field, a.getSwingOutputJointIndices(i), b.getSwingOutputJointIndices(i));
    }
}

void compareRDFRBF(Report& report, const rdf::RigDefinitionReader& a, const rdf::RigDefinitionReader& b) {
    const std::uint16_t poseN = cmpCount(report, "getRBFPoseCount()", a.getRBFPoseCount(), b.getRBFPoseCount());
    for (std::uint16_t i = 0; i < poseN; ++i) {
        char field[56];
        if (a.getRBFPoseName(i) != b.getRBFPoseName(i)) {
            std::snprintf(field, sizeof(field), "getRBFPoseName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
        std::snprintf(field, sizeof(field), "getRBFPoseInputRawControlIndices(%u)", i);
        cmpArray(report, field, a.getRBFPoseInputRawControlIndices(i), b.getRBFPoseInputRawControlIndices(i));
        std::snprintf(field, sizeof(field), "getRBFPoseOutputExpressionIndices(%u)", i);
        cmpArray(report, field, a.getRBFPoseOutputExpressionIndices(i), b.getRBFPoseOutputExpressionIndices(i));
    }
    const std::uint16_t solverN = cmpCount(report, "getRBFSolverCount()", a.getRBFSolverCount(), b.getRBFSolverCount());
    for (std::uint16_t i = 0; i < solverN; ++i) {
        char field[64];
        if (a.getRBFSolverName(i) != b.getRBFSolverName(i)) {
            std::snprintf(field, sizeof(field), "getRBFSolverName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, field, "string mismatch");
        }
        if (a.getRBFSolverType(i) != b.getRBFSolverType(i) ||
            a.getRBFSolverDistanceMethod(i) != b.getRBFSolverDistanceMethod(i) ||
            a.getRBFSolverFunctionType(i) != b.getRBFSolverFunctionType(i)) {
            std::snprintf(field, sizeof(field), "getRBFSolverType / DistanceMethod / FunctionType(%u)", i);
            addEntry(report, Report::Code::TupleMismatch, field, "tuple mismatch");
        }
        std::snprintf(field, sizeof(field), "getRBFSolverInputJointIndices(%u)", i);
        cmpArray(report, field, a.getRBFSolverInputJointIndices(i), b.getRBFSolverInputJointIndices(i));
        std::snprintf(field, sizeof(field), "getRBFSolverInputJointAttributes(%u)", i);
        cmpArray(report, field, a.getRBFSolverInputJointAttributes(i), b.getRBFSolverInputJointAttributes(i));
        std::snprintf(field, sizeof(field), "getRBFSolverInputJointAttributeRepresentations(%u)", i);
        cmpArray(report,
                 field,
                 a.getRBFSolverInputJointAttributeRepresentations(i),
                 b.getRBFSolverInputJointAttributeRepresentations(i));
        std::snprintf(field, sizeof(field), "getRBFSolverOutputPoseIndices(%u)", i);
        cmpArray(report, field, a.getRBFSolverOutputPoseIndices(i), b.getRBFSolverOutputPoseIndices(i));
    }
}

void compareRDFMaterials(Report& report, const rdf::RigDefinitionReader& a, const rdf::RigDefinitionReader& b) {
    const std::uint16_t typeN =
        cmpCount(report, "getTextureMapTypeCount()", a.getTextureMapTypeCount(), b.getTextureMapTypeCount());
    for (std::uint16_t i = 0; i < typeN; ++i) {
        if (a.getTextureMapTypeName(i) != b.getTextureMapTypeName(i)) {
            char f[40];
            std::snprintf(f, sizeof(f), "getTextureMapTypeName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, f, "string mismatch");
        }
    }
    const std::uint16_t mapN = cmpCount(report, "getTextureMapCount()", a.getTextureMapCount(), b.getTextureMapCount());
    for (std::uint16_t i = 0; i < mapN; ++i) {
        char f[64];
        if (a.getTextureMapName(i) != b.getTextureMapName(i)) {
            std::snprintf(f, sizeof(f), "getTextureMapName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, f, "string mismatch");
        }
        if (a.getTextureMapTypeIndex(i) != b.getTextureMapTypeIndex(i) || a.getTextureMapBase(i) != b.getTextureMapBase(i)) {
            std::snprintf(f, sizeof(f), "getTextureMapTypeIndex / getTextureMapBase(%u)", i);
            addEntry(report, Report::Code::TupleMismatch, f, "tuple mismatch");
        }
    }
    const std::uint16_t maskN = cmpCount(report, "getTextureMaskCount()", a.getTextureMaskCount(), b.getTextureMaskCount());
    for (std::uint16_t i = 0; i < maskN; ++i) {
        if (a.getTextureMaskName(i) != b.getTextureMaskName(i)) {
            char f[40];
            std::snprintf(f, sizeof(f), "getTextureMaskName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, f, "string mismatch");
        }
    }
    // Shaders reference global parameter / input pools by per-shader index
    // lists, and the pooling has no canonical form (de-duplicated vs private
    // blocks). The round-trip invariant is each shader's dereferenced content,
    // compared below; differing raw pool sizes are Repr, not a loss.
    if (a.getShaderParameterCount() != b.getShaderParameterCount()) {
        addEntry(report,
                 Report::Code::NonRigScalarMismatch,
                 "getShaderParameterCount()",
                 scalarDetail<int>(static_cast<int>(a.getShaderParameterCount()), static_cast<int>(b.getShaderParameterCount())));
    }
    if (a.getShaderInputCount() != b.getShaderInputCount()) {
        addEntry(report,
                 Report::Code::NonRigScalarMismatch,
                 "getShaderInputCount()",
                 scalarDetail<int>(static_cast<int>(a.getShaderInputCount()), static_cast<int>(b.getShaderInputCount())));
    }
    const std::uint16_t shaderN = cmpCount(report, "getShaderCount()", a.getShaderCount(), b.getShaderCount());
    for (std::uint16_t i = 0; i < shaderN; ++i) {
        char f[96];
        if (a.getShaderName(i) != b.getShaderName(i)) {
            std::snprintf(f, sizeof(f), "getShaderName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, f, "string mismatch");
        }
        if (a.getShaderType(i) != b.getShaderType(i)) {
            std::snprintf(f, sizeof(f), "getShaderType(%u)", i);
            addEntry(report, Report::Code::ScalarMismatch, f, "enum mismatch");
        }
        const auto ap = a.getShaderParameterIndices(i);
        const auto bp = b.getShaderParameterIndices(i);
        if (ap.size() != bp.size()) {
            std::snprintf(f, sizeof(f), "getShaderParameterIndices(%u)", i);
            addEntry(report,
                     Report::Code::ArrayMismatch,
                     f,
                     scalarDetail<int>(static_cast<int>(ap.size()), static_cast<int>(bp.size())));
        }
        const std::size_t paramN = ap.size() < bp.size() ? ap.size() : bp.size();
        for (std::size_t k = 0; k < paramN; ++k) {
            if (a.getShaderParameterName(ap[k]) != b.getShaderParameterName(bp[k]) ||
                a.getShaderParameterValue(ap[k]) != b.getShaderParameterValue(bp[k])) {
                std::snprintf(f,
                              sizeof(f),
                              "getShaderParameterName / getShaderParameterValue(shader=%u, param=%u)",
                              i,
                              static_cast<unsigned>(k));
                addEntry(report, Report::Code::TupleMismatch, f, "value mismatch");
            }
        }
        const auto ai = a.getShaderInputIndices(i);
        const auto bi = b.getShaderInputIndices(i);
        if (ai.size() != bi.size()) {
            std::snprintf(f, sizeof(f), "getShaderInputIndices(%u)", i);
            addEntry(report,
                     Report::Code::ArrayMismatch,
                     f,
                     scalarDetail<int>(static_cast<int>(ai.size()), static_cast<int>(bi.size())));
        }
        const std::size_t inputN = ai.size() < bi.size() ? ai.size() : bi.size();
        for (std::size_t k = 0; k < inputN; ++k) {
            if (a.getShaderInputName(ai[k]) != b.getShaderInputName(bi[k]) ||
                a.getShaderInputTextureMapTypeIndex(ai[k]) != b.getShaderInputTextureMapTypeIndex(bi[k])) {
                std::snprintf(f,
                              sizeof(f),
                              "getShaderInputName / getShaderInputTextureMapTypeIndex(shader=%u, input=%u)",
                              i,
                              static_cast<unsigned>(k));
                addEntry(report, Report::Code::TupleMismatch, f, "value mismatch");
            }
        }
    }
}

void compareRDFAux(Report& report, const rdf::RigDefinitionReader& a, const rdf::RigDefinitionReader& b) {
    // Joint symmetry (flat global tables).
    cmpArray(report, "getSymmetryJointMappings()", a.getSymmetryJointMappings(), b.getSymmetryJointMappings());
    cmpArray(report, "getSymmetryJointSides()", a.getSymmetryJointSides(), b.getSymmetryJointSides());
    // Mesh symmetry.
    const std::uint16_t symMeshN = cmpCount(report, "getSymmetryMeshCount()", a.getSymmetryMeshCount(), b.getSymmetryMeshCount());
    for (std::uint16_t i = 0; i < symMeshN; ++i) {
        char f[48];
        if (a.getSymmetryMeshMeshIndex(i) != b.getSymmetryMeshMeshIndex(i)) {
            std::snprintf(f, sizeof(f), "getSymmetryMeshMeshIndex(%u)", i);
            addEntry(report, Report::Code::ScalarMismatch, f, "index mismatch");
        }
        std::snprintf(f, sizeof(f), "getSymmetryMeshVertexMappings(%u)", i);
        cmpArray(report, f, a.getSymmetryMeshVertexMappings(i), b.getSymmetryMeshVertexMappings(i));
        std::snprintf(f, sizeof(f), "getSymmetryMeshVertexSides(%u)", i);
        cmpArray(report, f, a.getSymmetryMeshVertexSides(i), b.getSymmetryMeshVertexSides(i));
    }
    // SkinTransfer.
    const std::uint16_t skinN = cmpCount(report, "getSkinTransferCount()", a.getSkinTransferCount(), b.getSkinTransferCount());
    for (std::uint16_t i = 0; i < skinN; ++i) {
        char f[128];
        if (a.getSkinTransferGeometryMeshIndex(i) != b.getSkinTransferGeometryMeshIndex(i) ||
            a.getSkinTransferTargetMeshIndex(i) != b.getSkinTransferTargetMeshIndex(i) ||
            a.getSkinTransferSourceMeshIndex(i) != b.getSkinTransferSourceMeshIndex(i) ||
            a.getSkinTransferMappingCount(i) != b.getSkinTransferMappingCount(i)) {
            std::snprintf(f,
                          sizeof(f),
                          "getSkinTransferGeometryMeshIndex / TargetMeshIndex / SourceMeshIndex / MappingCount(%u)",
                          i);
            addEntry(report, Report::Code::TupleMismatch, f, "tuple mismatch");
        }
        const std::uint16_t mapN = minCount(a.getSkinTransferMappingCount(i), b.getSkinTransferMappingCount(i));
        for (std::uint16_t m = 0; m < mapN; ++m) {
            if (a.getSkinTransferTargetJointIndex(i, m) != b.getSkinTransferTargetJointIndex(i, m) ||
                !memcmpEq(a.getSkinTransferSourceJointIndices(i, m), b.getSkinTransferSourceJointIndices(i, m))) {
                std::snprintf(f,
                              sizeof(f),
                              "getSkinTransferTargetJointIndex / getSkinTransferSourceJointIndices(skinTransfer=%u, mapping=%u)",
                              i,
                              m);
                addEntry(report, Report::Code::MappingMismatch, f, "mapping mismatch");
            }
        }
    }
    // MixRegion.
    const std::uint16_t mixN = cmpCount(report, "getMixRegionCount()", a.getMixRegionCount(), b.getMixRegionCount());
    for (std::uint16_t i = 0; i < mixN; ++i) {
        char f[112];
        if (a.getMixRegionName(i) != b.getMixRegionName(i)) {
            std::snprintf(f, sizeof(f), "getMixRegionName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, f, "string mismatch");
        }
        if (!memcmpEq(a.getMixRegionJointIndices(i), b.getMixRegionJointIndices(i)) ||
            !memcmpEq(a.getMixRegionJointWeights(i), b.getMixRegionJointWeights(i)) ||
            !memcmpEq(a.getMixRegionSplitMapIndices(i), b.getMixRegionSplitMapIndices(i))) {
            std::snprintf(f,
                          sizeof(f),
                          "getMixRegionJointIndices / getMixRegionJointWeights / getMixRegionSplitMapIndices(%u)",
                          i);
            addEntry(report, Report::Code::ArrayMismatch, f, "array mismatch");
        }
    }
}

void compareRDFGroups(Report& report, const rdf::RigDefinitionReader& a, const rdf::RigDefinitionReader& b) {
    // Joint groups.
    const std::uint16_t jgN = cmpCount(report, "getJointGroupCount()", a.getJointGroupCount(), b.getJointGroupCount());
    for (std::uint16_t i = 0; i < jgN; ++i) {
        char f[48];
        if (a.getJointGroupName(i) != b.getJointGroupName(i)) {
            std::snprintf(f, sizeof(f), "getJointGroupName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, f, "string mismatch");
        }
        std::snprintf(f, sizeof(f), "getJointGroupJointIndices(%u)", i);
        cmpArray(report, f, a.getJointGroupJointIndices(i), b.getJointGroupJointIndices(i));
    }
    // Regions (distinct from the MixRegion layer in compareRDFAux).
    const std::uint16_t regN = cmpCount(report, "getRegionCount()", a.getRegionCount(), b.getRegionCount());
    for (std::uint16_t i = 0; i < regN; ++i) {
        char f[48];
        if (a.getRegionName(i) != b.getRegionName(i)) {
            std::snprintf(f, sizeof(f), "getRegionName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, f, "string mismatch");
        }
        std::snprintf(f, sizeof(f), "getRegionJointIndices(%u)", i);
        cmpArray(report, f, a.getRegionJointIndices(i), b.getRegionJointIndices(i));
    }
    // The DNA joint groups' per-group joint order follows the per-LOD joint
    // lists, which the round-trip canonicalizes, so compare set-aware: a
    // reorder is Order-only, a missing/extra joint is Content.
    if (!regionViewsDefined(a) || !regionViewsDefined(b)) {
        return;
    }
    const std::uint16_t dnaJgN =
        cmpCount(report, "getDNAJointGroupCount()", a.getDNAJointGroupCount(), b.getDNAJointGroupCount());
    for (std::uint16_t i = 0; i < dnaJgN; ++i) {
        char f[48];
        if (a.getDNAJointGroupName(i) != b.getDNAJointGroupName(i)) {
            std::snprintf(f, sizeof(f), "getDNAJointGroupName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, f, "string mismatch");
        }
        std::snprintf(f, sizeof(f), "getDNAJointGroupJointIndices(%u)", i);
        cmpIndexSet(report, f, a.getDNAJointGroupJointIndices(i), b.getDNAJointGroupJointIndices(i));
    }
}

void compareRDFSplits(Report& report, const rdf::RigDefinitionReader& a, const rdf::RigDefinitionReader& b) {
    // Split joints.
    const std::uint16_t sjN = cmpCount(report, "getSplitJointsCount()", a.getSplitJointsCount(), b.getSplitJointsCount());
    for (std::uint16_t i = 0; i < sjN; ++i) {
        char f[48];
        if (a.getSplitJointsJointGroupIndex(i) != b.getSplitJointsJointGroupIndex(i)) {
            std::snprintf(f, sizeof(f), "getSplitJointsJointGroupIndex(%u)", i);
            addEntry(report, Report::Code::ScalarMismatch, f, "index mismatch");
        }
        if (a.getSplitJointsMultiplier(i) != b.getSplitJointsMultiplier(i)) {
            std::snprintf(f, sizeof(f), "getSplitJointsMultiplier(%u)", i);
            addEntry(report, Report::Code::ScalarMismatch, f, "float mismatch");
        }
        const auto ra = a.getSplitJointsRotation(i);
        const auto rb = b.getSplitJointsRotation(i);
        if (ra.x != rb.x || ra.y != rb.y || ra.z != rb.z) {
            std::snprintf(f, sizeof(f), "getSplitJointsRotation(%u)", i);
            addEntry(report, Report::Code::TupleMismatch, f, "rotation tuple mismatch");
        }
    }
    // Split maps.
    const std::uint16_t smN = cmpCount(report, "getSplitMapCount()", a.getSplitMapCount(), b.getSplitMapCount());
    for (std::uint16_t i = 0; i < smN; ++i) {
        char f[48];
        if (a.getSplitMapName(i) != b.getSplitMapName(i)) {
            std::snprintf(f, sizeof(f), "getSplitMapName(%u)", i);
            addEntry(report, Report::Code::StringMismatch, f, "string mismatch");
        }
        if (a.getSplitMapMeshIndex(i) != b.getSplitMapMeshIndex(i)) {
            std::snprintf(f, sizeof(f), "getSplitMapMeshIndex(%u)", i);
            addEntry(report, Report::Code::ScalarMismatch, f, "index mismatch");
        }
        std::snprintf(f, sizeof(f), "getSplitMapWeights(%u)", i);
        cmpArray(report, f, a.getSplitMapWeights(i), b.getSplitMapWeights(i));
    }
}

// A function record as a span of words: the stored fields the reader exposes
// for it, each sequence length-prefixed, floats by bit pattern.
using KeyWords = pma::Vector<std::uint32_t>;

static void appendKeyWords(KeyWords& key, av::ConstArrayView<std::uint16_t> values) {
    key.push_back(static_cast<std::uint32_t>(values.size()));
    for (std::size_t i = 0; i < values.size(); ++i) {
        key.push_back(values[i]);
    }
}

static void appendKeyWords(KeyWords& key, av::ConstArrayView<float> values) {
    key.push_back(static_cast<std::uint32_t>(values.size()));
    for (std::size_t i = 0; i < values.size(); ++i) {
        key.push_back(impl::bitsOf(values[i]));
    }
}

static void splitFunctionKey(const rdf::RigDefinitionReader& reader, std::uint16_t i, KeyWords& key) {
    key.push_back(reader.getSplitExpressionFunctionSourceExpressionIndex(i));
    appendKeyWords(key, reader.getSplitExpressionFunctionSplitMapIndices(i));
    appendKeyWords(key, reader.getSplitExpressionFunctionSplitJointsIndices(i));
}

static void subtractFunctionKey(const rdf::RigDefinitionReader& reader, std::uint16_t i, KeyWords& key) {
    key.push_back(reader.getSubtractExpressionFunctionMinuendExpressionIndex(i));
    key.push_back(reader.getSubtractExpressionFunctionSubtrahendExpressionIndex(i));
    key.push_back(impl::bitsOf(reader.getSubtractExpressionFunctionMinuendMultiplier(i)));
    key.push_back(impl::bitsOf(reader.getSubtractExpressionFunctionSubtrahendMultiplier(i)));
}

static void sumFunctionKey(const rdf::RigDefinitionReader& reader, std::uint16_t i, KeyWords& key) {
    appendKeyWords(key, reader.getSumExpressionFunctionExpressionIndices(i));
    appendKeyWords(key, reader.getSumExpressionFunctionMultipliers(i));
}

static void phaseFunctionKey(const rdf::RigDefinitionReader& reader, std::uint16_t i, KeyWords& key) {
    key.push_back(reader.getPhaseExpressionFunctionSourceExpressionIndex(i));
    key.push_back(reader.getPhaseExpressionFunctionSourceExpressionPhase(i));
}

// One pool's records, back to back in `words` with a span per record.
struct PoolKeys {
    KeyWords words;
    pma::Vector<std::uint32_t> offsets;

    explicit PoolKeys(const pma::PolyAllocator<char>& alloc) :
        words{alloc},
        offsets{alloc} {
    }

    const std::uint32_t* begin(std::uint16_t i) const {
        return words.data() + offsets[i];
    }

    const std::uint32_t* end(std::uint16_t i) const {
        return words.data() + offsets[i + 1u];
    }

    bool less(std::uint16_t i, const PoolKeys& other, std::uint16_t j) const {
        return std::lexicographical_compare(begin(i), end(i), other.begin(j), other.end(j));
    }

    bool equal(std::uint16_t i, const PoolKeys& other, std::uint16_t j) const {
        const std::size_t n = static_cast<std::size_t>(end(i) - begin(i));
        return n == static_cast<std::size_t>(other.end(j) - other.begin(j)) &&
               (n == 0u || std::memcmp(begin(i), other.begin(j), n * sizeof(std::uint32_t)) == 0);
    }
};

static void collectPoolKeys(const rdf::RigDefinitionReader& reader,
                            std::uint16_t n,
                            void (*recordKey)(const rdf::RigDefinitionReader&, std::uint16_t, KeyWords&),
                            PoolKeys& keys) {
    keys.offsets.reserve(static_cast<std::size_t>(n) + 1u);
    keys.offsets.push_back(0u);
    for (std::uint16_t i = 0; i < n; ++i) {
        recordKey(reader, i, keys.words);
        keys.offsets.push_back(static_cast<std::uint32_t>(keys.words.size()));
    }
}

// `pool` names the getter family ("getSumExpressionFunction*"); a record on
// one side only is reported at its index on that side.
static void cmpFunctionPool(Report& report,
                            const char* pool,
                            const rdf::RigDefinitionReader& a,
                            const rdf::RigDefinitionReader& b,
                            std::uint16_t na,
                            std::uint16_t nb,
                            void (*recordKey)(const rdf::RigDefinitionReader&, std::uint16_t, KeyWords&)) {
    const pma::PolyAllocator<char> alloc{ReportAccess::memoryResource(report)};
    PoolKeys ka{alloc};
    PoolKeys kb{alloc};
    collectPoolKeys(a, na, recordKey, ka);
    collectPoolKeys(b, nb, recordKey, kb);
    if (na == nb && ka.offsets == kb.offsets && ka.words == kb.words) {
        return;
    }
    pma::Vector<std::uint16_t> ia{alloc};
    pma::Vector<std::uint16_t> ib{alloc};
    ia.reserve(na);
    ib.reserve(nb);
    for (std::uint16_t i = 0; i < na; ++i) {
        ia.push_back(i);
    }
    for (std::uint16_t i = 0; i < nb; ++i) {
        ib.push_back(i);
    }
    // Equal records order by index, so the copy reported as extra is the
    // highest-indexed one on every implementation.
    std::sort(ia.begin(), ia.end(), [&ka](std::uint16_t l, std::uint16_t r) {
        return ka.less(l, ka, r) || (ka.equal(l, ka, r) && l < r);
    });
    std::sort(ib.begin(), ib.end(), [&kb](std::uint16_t l, std::uint16_t r) {
        return kb.less(l, kb, r) || (kb.equal(l, kb, r) && l < r);
    });
    const auto where = [&alloc, pool](std::uint16_t index) -> pma::String<char> {
        char suffix[16];
        std::snprintf(suffix, sizeof(suffix), "(%u)", index);
        pma::String<char> out{alloc};
        out.append(pool);
        out.append(suffix);
        return out;
    };
    bool permuted = true;
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < na && j < nb) {
        if (ka.equal(ia[i], kb, ib[j])) {
            ++i;
            ++j;
            continue;
        }
        permuted = false;
        if (ka.less(ia[i], kb, ib[j])) {
            addEntry(report, Report::Code::RecordOnlyInExpected, where(ia[i]).c_str(), "record only in expected");
            ++i;
        } else {
            addEntry(report, Report::Code::RecordOnlyInGot, where(ib[j]).c_str(), "record only in got");
            ++j;
        }
    }
    for (; i < na; ++i) {
        permuted = false;
        addEntry(report, Report::Code::RecordOnlyInExpected, where(ia[i]).c_str(), "record only in expected");
    }
    for (; j < nb; ++j) {
        permuted = false;
        addEntry(report, Report::Code::RecordOnlyInGot, where(ib[j]).c_str(), "record only in got");
    }
    if (permuted) {
        pma::String<char> all{alloc};
        all.append(pool);
        all.append("()");
        addEntry(report, Report::Code::ListReordered, all.c_str(), "same function records, different order");
    }
}

void compareRDFFunctions(Report& report, const rdf::RigDefinitionReader& a, const rdf::RigDefinitionReader& b) {
    cmpCount(report,
             "getSplitExpressionFunctionCount()",
             a.getSplitExpressionFunctionCount(),
             b.getSplitExpressionFunctionCount());
    cmpFunctionPool(report,
                    "getSplitExpressionFunction*",
                    a,
                    b,
                    a.getSplitExpressionFunctionCount(),
                    b.getSplitExpressionFunctionCount(),
                    splitFunctionKey);
    cmpCount(report,
             "getSubtractExpressionFunctionCount()",
             a.getSubtractExpressionFunctionCount(),
             b.getSubtractExpressionFunctionCount());
    cmpFunctionPool(report,
                    "getSubtractExpressionFunction*",
                    a,
                    b,
                    a.getSubtractExpressionFunctionCount(),
                    b.getSubtractExpressionFunctionCount(),
                    subtractFunctionKey);
    cmpCount(report, "getSumExpressionFunctionCount()", a.getSumExpressionFunctionCount(), b.getSumExpressionFunctionCount());
    cmpFunctionPool(report,
                    "getSumExpressionFunction*",
                    a,
                    b,
                    a.getSumExpressionFunctionCount(),
                    b.getSumExpressionFunctionCount(),
                    sumFunctionKey);
    cmpCount(report,
             "getPhaseExpressionFunctionCount()",
             a.getPhaseExpressionFunctionCount(),
             b.getPhaseExpressionFunctionCount());
    cmpFunctionPool(report,
                    "getPhaseExpressionFunction*",
                    a,
                    b,
                    a.getPhaseExpressionFunctionCount(),
                    b.getPhaseExpressionFunctionCount(),
                    phaseFunctionKey);
}

}  // namespace detail

void compareDNAReaders(const dna::Reader& readerA, const dna::Reader& readerB, Report* report) {
    if (report == nullptr) {
        return;
    }
    const dna::Reader& a = readerA;
    const dna::Reader& b = readerB;
    // The legacy reader loads every layer a file indexes whatever its
    // version, and each layer is compared below, so the version alone is
    // not rig data: later in b within one generation is Repr. A writer
    // stamped earlier creates no later layer, so earlier, or another
    // generation, stays Content.
    if (a.getFileFormatGeneration() != b.getFileFormatGeneration() || b.getFileFormatVersion() < a.getFileFormatVersion()) {
        detail::addEntry(*report,
                         Report::Code::TupleMismatch,
                         "getFileFormatGeneration() / getFileFormatVersion()",
                         "generation/version mismatch");
    } else if (b.getFileFormatVersion() > a.getFileFormatVersion()) {
        detail::addEntry(*report,
                         Report::Code::NonRigScalarMismatch,
                         "getFileFormatVersion()",
                         detail::scalarDetail<int>(a.getFileFormatVersion(), b.getFileFormatVersion()));
    }
    // Shared loops are bounded by the smaller count so a divergent shape never
    // over-indexes; the count mismatch is recorded in the layer that owns it.
    const std::uint16_t numJoints = detail::minCount(a.getJointCount(), b.getJointCount());
    const std::uint16_t numLODs = detail::minCount(a.getLODCount(), b.getLODCount());
    const std::uint16_t numMeshes = detail::minCount(a.getMeshCount(), b.getMeshCount());
    detail::compareDescriptor(*report, a, b);
    detail::compareDefinition(*report, a, b, a);
    detail::compareBehavior(*report, a, b, numLODs, a);
    detail::compareJointBehaviorMetadata(*report, a, b, numJoints);
    detail::compareTwistSwingBehavior(*report, a, b);
    detail::compareRBFBehavior(*report, a, b, numLODs, a);
    detail::compareMLBehavior(*report, a, b, numLODs, numMeshes);
    detail::compareMLBehaviorExt(*report, a, b, a, b, b, a.getLODCount(), b.getLODCount());
    detail::compareGeometry(*report, a, b, numMeshes);
}

void compareRDFReaders(const rdf::RigDefinitionReader& readerA, const rdf::RigDefinitionReader& readerB, Report* report) {
    if (report == nullptr) {
        return;
    }
    const rdf::RigDefinitionReader& a = readerA;
    const rdf::RigDefinitionReader& b = readerB;
    // Schema-native layers.
    detail::compareRDFDescriptor(*report, a, b);
    detail::compareRDFJoint(*report, a, b);
    detail::compareRDFControl(*report, a, b);
    detail::compareRDFLOD(*report, a, b);
    detail::compareRDFMesh(*report, a, b);
    detail::compareRDFAnimatedMap(*report, a, b);
    // Behavior-math layers.
    detail::compareRDFExpression(*report, a, b);
    detail::compareRDFPSDDefinition(*report, a, b);
    detail::compareRDFPSDNet(*report, a, b);
    detail::compareRDFTwistSwing(*report, a, b);
    detail::compareRDFRBF(*report, a, b);
    detail::compareRDFGroups(*report, a, b);
    detail::compareRDFSplits(*report, a, b);
    detail::compareRDFFunctions(*report, a, b);
    detail::compareRDFMaterials(*report, a, b);
    detail::compareRDFAux(*report, a, b);
}

}  // namespace dna3tools
