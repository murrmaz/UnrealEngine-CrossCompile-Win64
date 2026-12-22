// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
//
// Legacy-DNA <-> dna3::Fragment converters. Must stay in a separate TU from
// the RDF converters. The layers in ConvertDNA<Layer>.cpp are TUs of their
// own: in one object the converters exceed the COFF section limit under MSVC
// v140 Debug.

#include <dna3tools/Convert.h>

#include "dna3tools/DNAConversion.h"
#include "dna3tools/DescriptorConventions.h"
#include "dna3tools/DriverActivity.h"
#include "dna3tools/FormatSchema.h"
#include "dna3tools/GUIToRaw.h"
#include "dna3tools/Ids.h"
#include "dna3tools/ImportPasses.h"
#include "dna3tools/Loss.h"
#include "dna3tools/MergeGuard.h"
#include "dna3tools/Objects.h"
#include "dna3tools/OutputStream.h"
#include "dna3tools/RDFMeshes.h"
#include "dna3tools/ReaderCompareCommon.h"
#include "dna3tools/Rehome.h"
#include "dna3tools/ReportAccess.h"

#include <dna3algo/LODs.h>
#include <dna3algo/Objects.h>

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Views.h>
#include <dna3/types/Aliases.h>

#include <arrayview/ArrayView.h>

#include <n2io/Macros.h>
#include <n2io/Unit.h>

#include <tdm/Ang.h>
#include <tdm/Computations.h>
#include <tdm/Quat.h>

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
#include <initializer_list>
#include <limits>
#include <string>
#include <utility>
#include <vector>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3tools {

bool poolOffsetWidthGate(const PoolOffsetWords& pool, std::uint32_t owner, std::uint64_t total) {
    if (poolOffsetHolds(total)) {
        return true;
    }
    std::fprintf(stderr,
                 "%s: the %s of %s %u state %llu %s, more than %s holds; the import refuses\n",
                 pool.pass,
                 pool.lists,
                 pool.owner,
                 owner,
                 static_cast<unsigned long long>(total),
                 pool.elements,
                 pool.offset);
    return false;
}

MeshNumVertices numVerticesOf(const dna::GeometryReader& reader, std::uint16_t mesh) {
    return numVerticesInOrder(
        [&]() -> std::uint64_t {
            return zippedLengthOf(reader.getVertexPositionXs(mesh),
                                  reader.getVertexPositionYs(mesh),
                                  reader.getVertexPositionZs(mesh));
        },
        [&]() { return reader.getSkinWeightsCount(mesh); },
        [&]() {
            const std::uint16_t numTargets = reader.getBlendShapeTargetCount(mesh);
            std::uint64_t end = 0u;
            for (std::uint16_t bt = 0; bt < numTargets; ++bt) {
                for (const std::uint32_t index : reader.getBlendShapeTargetVertexIndices(mesh, bt)) {
                    end = std::max<std::uint64_t>(end, std::uint64_t{index} + 1u);
                }
            }
            return end;
        });
}

std::uint32_t widestInfluenceSpanOf(const dna::GeometryReader& reader, std::uint16_t mesh, std::uint32_t numVertices) {
    const std::uint32_t numHeldVertices = std::min(reader.getSkinWeightsCount(mesh), numVertices);
    std::uint32_t widest = 0u;
    for (std::uint32_t v = 0; v < numHeldVertices; ++v) {
        widest = std::max(widest, static_cast<std::uint32_t>(reader.getSkinWeightsValues(mesh, v).size()));
    }
    return widest;
}

std::uint32_t widestInfluenceSpanOf(const dna3::Fragment& fragment, n2io::PersistentId mesh) {
    std::uint32_t widest = 0u;
    for (n2io::UnitId u = 0u; u < fragment.unitIdSpan(); ++u) {
        const auto skins = fragment.meshSkins(u).skins();
        for (n2io::LengthType i = 0u; i < skins.length(); ++i) {
            if (!(skins[i].meshId() == mesh)) {
                continue;
            }
            const auto lengths = skins[i].influenceLengths();
            for (n2io::LengthType v = 0u; v < lengths.length(); ++v) {
                widest = std::max<std::uint32_t>(widest, lengths[v]);
            }
        }
    }
    return widest;
}

void reportInfluenceCapsRaised(Report& report,
                               const char* format,
                               const impl::String& raised,
                               const pma::PolyAllocator<char>& alloc) {
    if (raised.empty()) {
        return;
    }
    auto note = impl::makeString("", 0u, alloc);
    note.append("skins: malformed ");
    note.append(format);
    note.append(" - a vertex carrying more influences than the maximum per vertex its mesh declares; the maximum "
                "raised to the widest vertex's, from the stated to the stored: ");
    note.append(raised);
    note.append("; every influence kept as stated");
    addNote(report, Report::Code::MeshSkinInfluencesPastMaximum, note);
}

dna3::TranslationMeasure translationMeasureToDNA3(dna::TranslationUnit u) {
    switch (u) {
    case dna::TranslationUnit::cm:
        return dna3::TranslationMeasure::CM;
    case dna::TranslationUnit::m:
        return dna3::TranslationMeasure::M;
    }
    return dna3::TranslationMeasure::Invalid;
}

dna::TranslationUnit translationMeasureFromDNA3(dna3::TranslationMeasure u) {
    switch (u) {
    case dna3::TranslationMeasure::M:
        return dna::TranslationUnit::m;
    case dna3::TranslationMeasure::CM:
    case dna3::TranslationMeasure::Invalid:
    default:
        return dna::TranslationUnit::cm;
    }
}

dna3::RotationMeasure rotationMeasureToDNA3(dna::RotationUnit u) {
    switch (u) {
    case dna::RotationUnit::degrees:
        return dna3::RotationMeasure::Degree;
    case dna::RotationUnit::radians:
        return dna3::RotationMeasure::Radian;
    }
    return dna3::RotationMeasure::Invalid;
}

dna::RotationUnit rotationMeasureFromDNA3(dna3::RotationMeasure u) {
    switch (u) {
    case dna3::RotationMeasure::Radian:
        return dna::RotationUnit::radians;
    case dna3::RotationMeasure::Degree:
    case dna3::RotationMeasure::Invalid:
    default:
        return dna::RotationUnit::degrees;
    }
}

dna3::FaceWinding faceWindingToDNA3(dna::FaceWindingOrder u) {
    switch (u) {
    case dna::FaceWindingOrder::ccw:
        return dna3::FaceWinding::CCW;
    case dna::FaceWindingOrder::cw:
        return dna3::FaceWinding::CW;
    }
    return dna3::FaceWinding::Invalid;
}

dna::FaceWindingOrder faceWindingFromDNA3(dna3::FaceWinding u) {
    switch (u) {
    case dna3::FaceWinding::CW:
        return dna::FaceWindingOrder::cw;
    case dna3::FaceWinding::CCW:
    case dna3::FaceWinding::Invalid:
    default:
        return dna::FaceWindingOrder::ccw;
    }
}

const char* dnaDescriptorConventionUnknown(const dna::DescriptorReader& reader) {
    const DescriptorConventions conventions{translationMeasureToDNA3(reader.getTranslationUnit()),
                                            rotationMeasureToDNA3(reader.getRotationUnit()),
                                            reader.getCoordinateSystem(),
                                            reader.getRotationSequence(),
                                            reader.getRotationSign(),
                                            faceWindingToDNA3(reader.getFaceWindingOrder())};
    return descriptorConventionUnknown(conventions);
}

const char* archetypeToString(dna::Archetype a) {
    switch (a) {
    case dna::Archetype::asian:
        return "asian";
    case dna::Archetype::black:
        return "black";
    case dna::Archetype::caucasian:
        return "caucasian";
    case dna::Archetype::hispanic:
        return "hispanic";
    case dna::Archetype::alien:
        return "alien";
    case dna::Archetype::other:
        return "other";
    }
    return "other";
}

dna::Archetype archetypeFromString(const char* s, std::size_t n) {
    auto eq = [&](const char* lit) {
        const std::size_t lit_n = std::strlen(lit);
        return n == lit_n && std::memcmp(s, lit, n) == 0;
    };
    if (eq("asian"))
        return dna::Archetype::asian;
    if (eq("black"))
        return dna::Archetype::black;
    if (eq("caucasian"))
        return dna::Archetype::caucasian;
    if (eq("hispanic"))
        return dna::Archetype::hispanic;
    if (eq("alien"))
        return dna::Archetype::alien;
    return dna::Archetype::other;
}

const char* genderToString(dna::Gender g) {
    switch (g) {
    case dna::Gender::male:
        return "male";
    case dna::Gender::female:
        return "female";
    case dna::Gender::other:
        return "other";
    }
    return "other";
}

dna::Gender genderFromString(const char* s, std::size_t n) {
    auto eq = [&](const char* lit) {
        const std::size_t lit_n = std::strlen(lit);
        return n == lit_n && std::memcmp(s, lit, n) == 0;
    };
    if (eq("male"))
        return dna::Gender::male;
    if (eq("female"))
        return dna::Gender::female;
    return dna::Gender::other;
}

namespace {

// One pair appended to the parallel metadata arrays, or nothing: a
// non-Mutable backing hands out unbound arrays and the engine may refuse
// a grow, and either refusal leaves both arrays at their previous length.
// The key is written before the value's resize: a nested handle survives
// its own resize, not a sibling's.
bool appendMetadataPair(dna3::Descriptor<dna3::ReadWrite>& desc, const char* key, const void* bytes, std::size_t nBytes) {
    auto keys = desc.metadataKeys();
    auto values = desc.metadataValues();
    if (!keys || !values) {
        return false;
    }
    const auto next = keys.length();
    const auto refuse = [&keys, &values, next]() {
        (void)keys.resize(next);
        (void)values.resize(next);
        return false;
    };
    if (!keys.resize(next + 1u)) {
        return false;
    }
    if (!values.resize(next + 1u)) {
        return refuse();
    }
    const std::size_t keyLen = std::strlen(key);
    N2IO_IGNORE_USELESS_CAST_PUSH
    auto k = keys[next];
    if (!k.resize(static_cast<n2io::LengthType>(keyLen))) {
        return refuse();
    }
    if (keyLen > 0u) {
        std::memcpy(k.data(), key, keyLen);
    }
    auto v = values[next];
    if (!v.resize(static_cast<n2io::LengthType>(nBytes))) {
        return refuse();
    }
    N2IO_IGNORE_USELESS_CAST_POP
    if (nBytes > 0u) {
        std::memcpy(v.data(), bytes, nBytes);
    }
    return true;
}

}  // namespace

bool appendMetadataKV(dna3::Descriptor<dna3::ReadWrite>& desc, const char* key, const char* value) {
    return appendMetadataPair(desc, key, value, std::strlen(value));
}

namespace {

// Record DNA's enumeration order of the types both formats can assign that
// no pass records at pairing or assignment time: the joints, and the RBF
// poses and solvers as `rbf` holds them. False, reported, when recording
// an order refuses.
bool recordDNAFormatOrder(const dna::Reader& reader,
                          const StoredRBFObjects& rbf,
                          dna3::Fragment& fragment,
                          const pma::PolyAllocator<char>& alloc) {
    const dna3::Fragment& cfrag = fragment;

    {
        const auto ordered = resolveExistingPids(
            cfrag,
            Format::DNA,
            dna3::objects::Joint,
            [&](std::uint32_t L) { return cfrag.joints(L); },
            reader.getJointCount(),
            [&](std::uint16_t i) { return reader.getJointName(i); },
            alloc);
        if (recordFormatOrder(fragment, Format::DNA, dna3::objects::Joint, ordered) == n2io::kInvalidSlot) {
            return passRefused("recordDNAFormatOrder", "recording DNA's joint order");
        }
    }
    // Meshes: recorded at pairing / assignment time by dnaDefinitionToDNA3.
    // Controls: recorded at assignment / pairing time by dnaControlIdentitiesToDNA3
    // and the dnaDefinitionToDNA3 merge fork.
    // Animated maps: recorded at pairing / assignment time by dnaDefinitionToDNA3
    // (membership lives in the list).
    if (recordFormatOrder(fragment, Format::DNA, dna3::objects::RBFPose, rbf.poses) == n2io::kInvalidSlot) {
        return passRefused("recordDNAFormatOrder", "recording DNA's RBF pose order");
    }
    if (recordFormatOrder(fragment, Format::DNA, dna3::objects::RBFSolver, rbf.solvers) == n2io::kInvalidSlot) {
        return passRefused("recordDNAFormatOrder", "recording DNA's RBF solver order");
    }
    // PSD nets + GUI-to-Raw record: recorded at pairing / assignment time by
    // dnaBehaviorToDNA3 (membership lives in those lists).
    return true;
}

}  // namespace

bool dnaSourceToDNA3(const dna::HeaderReader& header,
                     const dna::DescriptorReader& descriptor,
                     dna3::Fragment& fragment,
                     const pma::PolyAllocator<char>& alloc) {
    const auto complexity = descriptor.getDBComplexity();
    return recordFormatSource(fragment,
                              Format::DNA,
                              FormatSource{header.getFileFormatGeneration(),
                                           header.getFileFormatVersion(),
                                           descriptor.getDBMaxLOD(),
                                           impl::makeString(complexity.data(), complexity.size(), alloc)});
}

void dna3HeaderToDNA(const dna3::Fragment& fragment,
                     dna::HeaderWriter& writer,
                     const DNALayersWritten& written,
                     Report& report,
                     const pma::PolyAllocator<char>& alloc) {
    FormatSource source{0u, 0u, 0u, impl::makeString("", 0u, alloc)};
    if (!readFormatSource(fragment, Format::DNA, source) || source.fileGeneration == 0u) {
        return;  // DNA authored nothing here or states no generation; the writer's own default version stands
    }
    std::uint16_t generation = source.fileGeneration;
    std::uint16_t version = source.fileVersion;
    // The layers' own versions: RBF behavior, joint behavior metadata and
    // twist / swing v2.4; RBF Ext v2.5; ML behavior with its Ext v2.6;
    // DescriptorExt v2.8 (the legacy CoordinateSystemConverter raises the
    // same way after converting).
    std::uint16_t floor = 0u;
    if (written.rbfBehavior || written.jointBehaviorMetadata || written.twistSwingBehavior) {
        floor = 4u;
    }
    if (written.rbfBehaviorExt) {
        floor = 5u;
    }
    if (written.machineLearnedBehavior) {
        floor = 6u;
    }
    if (written.descriptorExt) {
        floor = 8u;
    }
    if (generation == 2u && version < floor) {
        char note[96];
        std::snprintf(note,
                      sizeof(note),
                      "DNA file version 2.%u recorded; the layers written enter at 2.%u, which the file states",
                      static_cast<unsigned>(version),
                      static_cast<unsigned>(floor));
        addNote(report, Report::Code::DNAFileVersionRaised, note);
        version = floor;
    }
    writer.setFileFormatGeneration(generation);
    writer.setFileFormatVersion(version);
}

bool dnaDescriptorToDNA3(const dna::DescriptorReader& reader,
                         dna3::Fragment& fragment,
                         bool merge,
                         const pma::PolyAllocator<char>& alloc) {
    // The FIRST importer owns the shared descriptor fields. The caller
    // determines `merge` BEFORE any unit is authored: detecting it here would
    // misread the units earlier import steps already materialised.
    auto desc = fragment.descriptor();
    const auto refused = [](const char* convention) {
        std::fprintf(stderr,
                     "importDNABytes: authoring the DNA's %s into the DNA3 descriptor refused; the import "
                     "refuses\n",
                     convention);
        return false;
    };

    if (!merge) {
        const std::uint16_t numLODs = reader.getLODCount();
        if (dna3algo::setLODRanges(&fragment, numLODs).status != dna3algo::Status::Ok) {
            std::fprintf(stderr,
                         "importDNABytes: the DNA declares %u LODs, a count the DNA3 descriptor refuses; the "
                         "import refuses\n",
                         static_cast<unsigned>(numLODs));
            return false;
        }

        const auto dbName = reader.getDBName();
        if (!writeStringToBuffer(desc.databaseName(), dbName)) {
            return refused("database name");
        }

        const auto rigName = reader.getName();
        if (!writeStringToBuffer(desc.assetName(), rigName)) {
            return refused("name");
        }

        // DNA has no separate fragment-name field; leave fragmentName empty.

        if (!desc.setTranslationMeasure(translationMeasureToDNA3(reader.getTranslationUnit()))) {
            return refused("translation unit");
        }
        if (!desc.setRotationMeasure(rotationMeasureToDNA3(reader.getRotationUnit()))) {
            return refused("rotation unit");
        }
        if (!desc.setCoordinateSystem(reader.getCoordinateSystem())) {
            return refused("coordinate system");
        }
        if (!desc.setRotationSequence(reader.getRotationSequence())) {
            return refused("rotation sequence");
        }
        if (!desc.setRotationSigns(reader.getRotationSign())) {
            return refused("rotation signs");
        }
        if (!desc.setFaceWindingOrder(faceWindingToDNA3(reader.getFaceWindingOrder()))) {
            return refused("face winding order");
        }
    }

    if (merge) {
        // Only the rig's name, which RDF does not state, rides a dna.* KV
        // overlay; the convention fields (units, coordinate system,
        // sequence, signs, winding) are NEVER stashed as KVs - they are live
        // schema data the coordinate-system converter rewrites, and a stale
        // overlay would pair converted data with pre-conversion conventions
        // on export. A convention the first importer left unauthored did not
        // gate this source and is adopted from it.
        if (desc.translationMeasure() == dna3::TranslationMeasure::Invalid &&
            !desc.setTranslationMeasure(translationMeasureToDNA3(reader.getTranslationUnit()))) {
            return refused("translation unit");
        }
        if (desc.rotationMeasure() == dna3::RotationMeasure::Invalid &&
            !desc.setRotationMeasure(rotationMeasureToDNA3(reader.getRotationUnit()))) {
            return refused("rotation unit");
        }
        if (!desc.coordinateSystem().valid<float>() && !desc.setCoordinateSystem(reader.getCoordinateSystem())) {
            return refused("coordinate system");
        }
        if (!rotationSignsAuthored(desc.rotationSigns()) && !desc.setRotationSigns(reader.getRotationSign())) {
            return refused("rotation signs");
        }
        if (desc.faceWindingOrder() == dna3::FaceWinding::Invalid &&
            !desc.setFaceWindingOrder(faceWindingToDNA3(reader.getFaceWindingOrder()))) {
            return refused("face winding order");
        }
        {
            const auto rigName = reader.getName();
            const auto v = impl::makeString(rigName.data(), rigName.size(), alloc);
            if (!appendMetadataKV(desc, "dna.name", v.c_str())) {
                return false;
            }
        }
    }

    // DNA-only scalars round-trip via stable `dna.*` metadata keys; they are
    // deliberately not schema fields.
    if (!appendMetadataKV(desc, "dna.archetype", archetypeToString(reader.getArchetype())) ||
        !appendMetadataKV(desc, "dna.gender", genderToString(reader.getGender()))) {
        return false;
    }
    {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%u", static_cast<unsigned>(reader.getAge()));
        if (!appendMetadataKV(desc, "dna.age", buf)) {
            return false;
        }
    }
    const auto numKvs = reader.getMetaDataCount();
    for (std::uint32_t i = 0; i < numKvs; ++i) {
        const auto key = reader.getMetaDataKey(i);
        const auto value = reader.getMetaDataValue(key.data());
        if (!appendMetadataKV(desc,
                              impl::makeString(key.data(), key.size(), alloc).c_str(),
                              impl::makeString(value.data(), value.size(), alloc).c_str())) {
            return false;
        }
    }
    return true;
}

dna3::JointAttribute3 canonicalTranslationTags() {
    return dna3::JointAttribute3{dna3::JointAttribute::TranslationX,
                                 dna3::JointAttribute::TranslationY,
                                 dna3::JointAttribute::TranslationZ};
}

dna3::JointAttribute4 rotationTags(bool quaternion) {
    if (quaternion) {
        return dna3::JointAttribute4{dna3::JointAttribute::QuaternionX,
                                     dna3::JointAttribute::QuaternionY,
                                     dna3::JointAttribute::QuaternionZ,
                                     dna3::JointAttribute::QuaternionW};
    }
    return dna3::JointAttribute4{dna3::JointAttribute::EulerX,
                                 dna3::JointAttribute::EulerY,
                                 dna3::JointAttribute::EulerZ,
                                 dna3::JointAttribute::Invalid};
}

bool quaternionRotationTags(const dna3::JointAttribute4& tags) {
    for (std::uint32_t slot = 0; slot < 4u; ++slot) {
        if (inFamily(tags[slot], dna3::JointAttribute::QuaternionX, 4u)) {
            return true;
        }
    }
    return false;
}

tdm::fvec3 vectorOfTaggedRecord(const tdm::fvec3& values, const dna3::JointAttribute3& tags, dna3::JointAttribute familyX) {
    tdm::fvec3 out{};
    for (std::uint32_t slot = 0; slot < 3u; ++slot) {
        const auto tag = tags[slot];
        const std::uint32_t component = inFamily(tag, familyX, 3u) ? componentOf(tag, familyX, 3u) : slot;
        out[component] = values[slot];
    }
    return out;
}

tdm::fvec3 eulerOfTaggedRecord(const tdm::fvec4& values, const dna3::JointAttribute4& tags) {
    tdm::fvec3 out{};
    for (std::uint32_t slot = 0; slot < 4u; ++slot) {
        const auto tag = tags[slot];
        if (inFamily(tag, dna3::JointAttribute::EulerX, 3u)) {
            out[componentOf(tag, dna3::JointAttribute::EulerX, 3u)] = values[slot];
        } else if (tag == dna3::JointAttribute::Invalid && slot < 3u) {
            out[slot] = values[slot];
        }
    }
    return out;
}

tdm::fvec4 quaternionOfTaggedRecord(const tdm::fvec4& values, const dna3::JointAttribute4& tags) {
    tdm::fvec4 out{};
    for (std::uint32_t slot = 0; slot < 4u; ++slot) {
        const auto tag = tags[slot];
        const std::uint32_t component =
            inFamily(tag, dna3::JointAttribute::QuaternionX, 4u) ? componentOf(tag, dna3::JointAttribute::QuaternionX, 4u) : slot;
        out[component] = values[slot];
    }
    return out;
}

dna::RotationRepresentation rotationRepFromDNA3(const dna3::JointAttribute4& tags) {
    return quaternionRotationTags(tags) ? dna::RotationRepresentation::Quaternion : dna::RotationRepresentation::EulerAngles;
}

RotationConventions rotationConventionsOf(const dna3::Fragment& fragment) {
    const auto descriptor = fragment.descriptor();
    return RotationConventions{descriptor.rotationMeasure(), descriptor.rotationSequence(), descriptor.rotationSigns()};
}

DescriptorConventions descriptorConventionsOf(const dna3::Fragment& fragment) {
    const auto descriptor = fragment.descriptor();
    return DescriptorConventions{descriptor.translationMeasure(),
                                 descriptor.rotationMeasure(),
                                 descriptor.coordinateSystem(),
                                 descriptor.rotationSequence(),
                                 descriptor.rotationSigns(),
                                 descriptor.faceWindingOrder()};
}

double inRotationMeasure(double radians, dna3::RotationMeasure unit) {
    return unit == dna3::RotationMeasure::Radian ? radians : tdm::degrees(radians);
}

static float toRadians(float angle, dna3::RotationMeasure unit) {
    return unit == dna3::RotationMeasure::Radian ? angle : tdm::radians(angle);
}

tdm::fvec4 quaternionOfEuler(const tdm::fvec3& euler, const RotationConventions& conventions) {
    const tdm::rad3<double> radians{tdm::rad<double>{static_cast<double>(toRadians(euler[0], conventions.unit))},
                                    tdm::rad<double>{static_cast<double>(toRadians(euler[1], conventions.unit))},
                                    tdm::rad<double>{static_cast<double>(toRadians(euler[2], conventions.unit))}};
    tdm::quat<double> q{radians, conventions.sequence, conventions.signs};
    q.normalize();
    return tdm::fvec4{tdm::vec4<double>{q.x, q.y, q.z, q.w}};
}

tdm::fvec3 eulerOfQuaternion(const tdm::fvec4& quaternion, const RotationConventions& conventions) {
    const tdm::vec4<double> wide{quaternion};
    const double largest =
        std::max(std::max(std::fabs(wide[0]), std::fabs(wide[1])), std::max(std::fabs(wide[2]), std::fabs(wide[3])));
    if (largest == 0.0) {
        return tdm::fvec3{};
    }
    const tdm::vec4<double> scaled = wide / largest;
    tdm::quat<double> q{scaled[0], scaled[1], scaled[2], scaled[3]};
    if (!std::isfinite(q.length2())) {
        return tdm::fvec3{};
    }
    q.normalize();
    const auto radians = q.euler(conventions.sequence, conventions.signs);
    return tdm::fvec3{tdm::vec3<double>{inRotationMeasure(radians[0].value, conventions.unit),
                                        inRotationMeasure(radians[1].value, conventions.unit),
                                        inRotationMeasure(radians[2].value, conventions.unit)}};
}

bool isZeroRecord(const tdm::fvec4& record) {
    return record == tdm::fvec4{};
}

// Whether `reencoded`, on its w >= 0 hemisphere, is `record` on its own
// rather than the antipode: the two name one rotation, so their dot is
// about +1 or -1.
static bool reproducesOnHemisphere(const tdm::fvec4& record, const tdm::fvec4& reencoded) {
    const bool flipped = (record[3] < 0.0f) != (reencoded[3] < 0.0f);
    const float dot = tdm::dot(record, reencoded);
    return flipped ? dot < 0.0f : dot > 0.0f;
}

bool deltaEulerOfQuaternion(const tdm::fvec4& quaternion, const RotationConventions& conventions, tdm::fvec3& euler) {
    euler = tdm::fvec3{};
    if (!(std::isfinite(quaternion[0]) && std::isfinite(quaternion[1]) && std::isfinite(quaternion[2]) &&
          std::isfinite(quaternion[3]))) {
        return false;
    }
    if (isZeroRecord(quaternion)) {
        return true;
    }
    const auto decoded = eulerOfQuaternion(quaternion, conventions);
    euler = decoded;
    if (reproducesOnHemisphere(quaternion, quaternionOfEuler(decoded, conventions))) {
        return true;
    }
    // The components, largest magnitude first, ties in component order.
    std::uint32_t order[3] = {0u, 1u, 2u};
    for (std::uint32_t i = 1; i < 3u; ++i) {
        for (std::uint32_t j = i; j > 0u && std::fabs(decoded[order[j]]) > std::fabs(decoded[order[j - 1]]); --j) {
            std::swap(order[j], order[j - 1]);
        }
    }
    const float turn = static_cast<float>(inRotationMeasure(2.0 * tdm::pi(), conventions.unit));
    for (const float direction : {-1.0f, 1.0f}) {
        for (const std::uint32_t c : order) {
            auto candidate = decoded;
            candidate[c] += (decoded[c] < 0.0f ? -direction : direction) * turn;
            if (reproducesOnHemisphere(quaternion, quaternionOfEuler(candidate, conventions))) {
                euler = candidate;
                return true;
            }
        }
    }
    const float infinity = std::numeric_limits<float>::infinity();
    for (int ulps = 1; ulps <= 256; ulps *= 2) {
        for (const std::uint32_t c : order) {
            for (const float toward : {-infinity, infinity}) {
                auto candidate = decoded;
                for (int step = 0; step < ulps; ++step) {
                    candidate[c] = std::nextafter(candidate[c], toward);
                }
                if (reproducesOnHemisphere(quaternion, quaternionOfEuler(candidate, conventions))) {
                    euler = candidate;
                    return true;
                }
            }
        }
    }
    return false;
}

dna3::TwistAxis twistAxisToDNA3(dna::TwistAxis v) {
    switch (v) {
    case dna::TwistAxis::X:
        return dna3::TwistAxis::X;
    case dna::TwistAxis::Y:
        return dna3::TwistAxis::Y;
    case dna::TwistAxis::Z:
        return dna3::TwistAxis::Z;
    }
    return dna3::TwistAxis::Invalid;
}

dna::TwistAxis twistAxisFromDNA3(dna3::TwistAxis v) {
    switch (v) {
    case dna3::TwistAxis::Y:
        return dna::TwistAxis::Y;
    case dna3::TwistAxis::Z:
        return dna::TwistAxis::Z;
    case dna3::TwistAxis::X:
    case dna3::TwistAxis::Invalid:
    default:
        return dna::TwistAxis::X;
    }
}

bool dnaJointBehaviorMetadataToDNA3(const dna::JointBehaviorMetadataReader& reader,
                                    const dna::DefinitionReader& defReader,
                                    dna3::Fragment& fragment,
                                    Report& report,
                                    const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numJoints = defReader.getJointCount();
    // DNA joint g -> row pairing: name matches first, leftovers by ordinal -
    // the same pairing every import pass uses, so joints the formats
    // name differently still land on their paired row.
    const dna3::Fragment& cfrag = fragment;
    const auto resolved = resolveExistingPids(
        cfrag,
        Format::DNA,
        dna3::objects::Joint,
        [&](std::uint32_t L) { return cfrag.joints(L); },
        numJoints,
        [&](std::uint16_t i) { return defReader.getJointName(i); },
        alloc);
    auto gOfLo = impl::makeHashed<impl::KeyIndexMap>(alloc);  // pid.lo unique per fragment
    gOfLo.reserve(resolved.size());
    for (std::uint16_t g = 0; g < numJoints; ++g) {
        gOfLo.emplace(resolved[g].lo, g);
    }
    // A Euler-flagged joint keeps its Euler record; a Quaternion-flagged
    // joint's record is converted and re-tagged below. Both walks read every
    // chunk holding a joint, as the definition pass shapes them; a chunk
    // holding none is not asked through the mutable view, which would create
    // its unit.
    const n2io::UnitId span = chunkSpanOf(cfrag);
    for (n2io::UnitId chunk = 0u; chunk < span; ++chunk) {
        if (cfrag.joints(chunk).ids().length() == 0u) {
            continue;
        }
        auto joints = fragment.joints(chunk);
        const auto ids = joints.ids();
        const auto length = ids.length();
        if (!joints.neutralRotationAttributes().resize(length)) {
            std::fprintf(stderr,
                         "dnaJointBehaviorMetadataToDNA3: shaping the %u rotation tag record(s) of chunk %u refused; the import "
                         "refuses\n",
                         static_cast<unsigned>(length),
                         chunk);
            return false;
        }
        auto tags = fragment.joints(chunk).neutralRotationAttributes();
        for (std::uint32_t i = 0; i < length; ++i) {
            const auto it = gOfLo.find(ids[i].lo);
            if (it == gOfLo.end() || reader.getJointRotationRepresentation(static_cast<std::uint16_t>(it->second)) ==
                                         dna::RotationRepresentation::Quaternion) {
                continue;
            }
            tags[i] = rotationTags(false);
        }
    }
    // A Quaternion-flagged joint stores quaternions: its Euler neutral and
    // its Euler rotation delta columns convert under the rig's conventions.
    auto quaternionJoints = impl::makeHashed<impl::PidIndexMap>(alloc);
    impl::DroppedIndices flagged;
    for (std::uint16_t g = 0; g < numJoints; ++g) {
        if (reader.getJointRotationRepresentation(g) == dna::RotationRepresentation::Quaternion) {
            const std::uint32_t index = static_cast<std::uint32_t>(g);
            quaternionJoints.emplace(resolved[g], index);
            flagged.add(g);
        }
    }
    if (quaternionJoints.empty()) {
        return true;
    }
    const auto conventions = rotationConventionsOf(cfrag);
    for (n2io::UnitId chunk = 0u; chunk < span; ++chunk) {
        const auto ids = cfrag.joints(chunk).ids();
        for (std::uint32_t i = 0; i < ids.length(); ++i) {
            if (quaternionJoints.find(ids[i]) == quaternionJoints.end()) {
                continue;
            }
            const auto tags = cfrag.joints(chunk).neutralRotationAttributes()[i];
            auto rotations = fragment.joints(chunk).neutralRotations();
            rotations[i] = quaternionOfEuler(eulerOfTaggedRecord(rotations[i], tags), conventions);
            fragment.joints(chunk).neutralRotationAttributes()[i] = rotationTags(true);
        }
    }
    std::size_t reencodedRows = 0;
    if (!quaternionizeDeltaRows(fragment, quaternionJoints, conventions, reencodedRows, alloc)) {
        return false;
    }
    // Not a refusal: the import succeeds, but the re-encoded values are no
    // longer byte-exact against the legacy file.
    char note[448];
    std::snprintf(note,
                  sizeof(note),
                  "joints %zu..%zu: %zu joint(s) flagged Quaternion, their neutral rotations and %zu Euler delta row(s) "
                  "re-encoded as quaternions; an export gives each back as the same rotation within "
                  "kReencodedRotationToleranceDegrees (%g degrees), not the same numbers; every other value bit for bit",
                  flagged.first,
                  flagged.last,
                  flagged.numIndices,
                  reencodedRows,
                  static_cast<double>(detail::kReencodedRotationToleranceDegrees));
    addNote(report, Report::Code::QuaternionFlaggedJointRotationsReencoded, note);
    return true;
}

bool quaternionizeDeltaRows(dna3::Fragment& fragment,
                            const impl::PidIndexMap& quaternionJoints,
                            const RotationConventions& conventions,
                            std::size_t& reencodedRows,
                            const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    reencodedRows = 0;
    const dna3::Fragment& cfrag = fragment;
    for (n2io::UnitId L = 0; L < chunkSpanOf(cfrag); ++L) {
        const auto numBlocks = cfrag.deltaBlocks(static_cast<std::uint32_t>(L)).blocks().length();
        for (std::uint32_t g = 0; g < numBlocks; ++g) {
            auto jointIds = impl::makeVec<n2io::PersistentId>(alloc);
            auto attributes = impl::makeVec<dna3::JointAttribute>(alloc);
            auto deltas = impl::makeVec<float>(alloc);
            n2io::LengthType numCols = 0;
            {
                const auto row = cfrag.deltaBlocks(static_cast<std::uint32_t>(L)).blocks()[g];
                const auto rowJoints = row.jointIds();
                const auto rowAttributes = row.attributes();
                const auto rowDeltas = row.deltas();
                const auto numRows = std::min(rowJoints.length(), rowAttributes.length());
                // A block naming no group or not at rows x its columns is
                // not a matrix to re-encode.
                const auto groupSlot = cfrag.deltaGroups().ids().slot(row.deltaGroupId());
                if (numRows == 0u || groupSlot == n2io::kInvalidSlot) {
                    continue;
                }
                numCols = row.controlIds().length();
                if (rowDeltas.length() != numRows * numCols) {
                    continue;
                }
                bool any = false;
                for (n2io::LengthType r = 0; r < numRows; ++r) {
                    jointIds.push_back(rowJoints[r]);
                    attributes.push_back(rowAttributes[r]);
                    any = any || quaternionJoints.find(rowJoints[r]) != quaternionJoints.end();
                }
                if (!any) {
                    continue;
                }
                for (n2io::LengthType i = 0; i < rowDeltas.length(); ++i) {
                    deltas.push_back(rowDeltas[i]);
                }
            }
            // Each quaternion joint's EulerX/Y/Z rows in this chunk combine into
            // QuaternionX..W rows at the first one's place; a column with zero
            // Euler deltas is the identity, written all-zero.
            auto outJoints = impl::makeVec<n2io::PersistentId>(alloc);
            auto outAttributes = impl::makeVec<dna3::JointAttribute>(alloc);
            auto outDeltas = impl::makeVec<float>(alloc);
            pma::Vector<bool> consumed(jointIds.size(), false, alloc);
            for (std::size_t r = 0; r < jointIds.size(); ++r) {
                if (consumed[r]) {
                    continue;
                }
                const bool rotation = inFamily(attributes[r], dna3::JointAttribute::EulerX, 3u);
                if (!rotation || quaternionJoints.find(jointIds[r]) == quaternionJoints.end()) {
                    outJoints.push_back(jointIds[r]);
                    outAttributes.push_back(attributes[r]);
                    outDeltas.insert(outDeltas.end(),
                                     deltas.begin() + static_cast<std::ptrdiff_t>(r * numCols),
                                     deltas.begin() + static_cast<std::ptrdiff_t>((r + 1u) * numCols));
                    continue;
                }
                std::size_t componentRow[3] = {jointIds.size(), jointIds.size(), jointIds.size()};
                for (std::size_t k = r; k < jointIds.size(); ++k) {
                    if (!(jointIds[k] == jointIds[r])) {
                        continue;
                    }
                    for (std::uint32_t c = 0; c < 3u; ++c) {
                        if (attributes[k] == componentAttribute(dna3::JointAttribute::EulerX, c, 3u) &&
                            componentRow[c] == jointIds.size()) {
                            componentRow[c] = k;
                            consumed[k] = true;
                            ++reencodedRows;
                        }
                    }
                }
                pma::Vector<float> quartet(static_cast<std::size_t>(4u * numCols), 0.0f, alloc);
                for (n2io::LengthType col = 0; col < numCols; ++col) {
                    tdm::fvec3 euler{};
                    for (std::uint32_t c = 0; c < 3u; ++c) {
                        if (componentRow[c] != jointIds.size()) {
                            N2IO_IGNORE_USELESS_CAST_PUSH
                            euler[c] = deltas[static_cast<std::size_t>(componentRow[c] * numCols + col)];
                            N2IO_IGNORE_USELESS_CAST_POP
                        }
                    }
                    if (euler == tdm::fvec3{}) {
                        continue;
                    }
                    const auto record = quaternionOfEuler(euler, conventions);
                    for (std::uint32_t c = 0; c < 4u; ++c) {
                        quartet[static_cast<std::size_t>(c * numCols + col)] = record[c];
                    }
                }
                for (std::uint32_t c = 0; c < 4u; ++c) {
                    outJoints.push_back(jointIds[r]);
                    outAttributes.push_back(componentAttribute(dna3::JointAttribute::QuaternionX, c, 4u));
                }
                outDeltas.insert(outDeltas.end(), quartet.begin(), quartet.end());
            }
            // Without propagation, the matrix rewritten whole below.
            const auto newRows = static_cast<n2io::LengthType>(outJoints.size());
            if (!fragment.deltaBlocks(static_cast<std::uint32_t>(L))
                     .blocks()[g]
                     .jointIds()
                     .resize(newRows, n2io::Propagation::Off)) {
                std::fprintf(stderr,
                             "dnaJointBehaviorMetadataToDNA3: reshaping the joint rows of delta block %u of chunk %u for its "
                             "quaternion rows refused; the import refuses\n",
                             g,
                             static_cast<unsigned>(L));
                return false;
            }
            if (!fragment.deltaBlocks(static_cast<std::uint32_t>(L))
                     .blocks()[g]
                     .attributes()
                     .resize(newRows, n2io::Propagation::Off)) {
                std::fprintf(stderr,
                             "dnaJointBehaviorMetadataToDNA3: reshaping the attribute rows of delta block %u of chunk %u for its "
                             "quaternion rows refused; the import refuses\n",
                             g,
                             static_cast<unsigned>(L));
                return false;
            }
            if (!fragment.deltaBlocks(static_cast<std::uint32_t>(L))
                     .blocks()[g]
                     .deltas()
                     .resize(newRows * numCols, n2io::Propagation::Off)) {
                std::fprintf(stderr,
                             "dnaJointBehaviorMetadataToDNA3: reshaping the deltas of delta block %u of chunk %u for its "
                             "quaternion rows refused; the import refuses\n",
                             g,
                             static_cast<unsigned>(L));
                return false;
            }
            {
                auto column = fragment.deltaBlocks(static_cast<std::uint32_t>(L)).blocks()[g].jointIds();
                for (std::size_t r = 0; r < newRows; ++r) {
                    column[r] = outJoints[r];
                }
            }
            {
                auto column = fragment.deltaBlocks(static_cast<std::uint32_t>(L)).blocks()[g].attributes();
                for (std::size_t r = 0; r < newRows; ++r) {
                    column[r] = outAttributes[r];
                }
            }
            {
                auto column = fragment.deltaBlocks(static_cast<std::uint32_t>(L)).blocks()[g].deltas();
                for (std::size_t i = 0; i < column.length(); ++i) {
                    column[i] = outDeltas[i];
                }
            }
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

// Reverse mesh helpers: DNA's mesh list numbers names, geometry, skin and
// mappings alike, each mesh by its slot.
pma::UnorderedMap<n2io::PersistentId, std::uint16_t> buildDNAMeshPidToGlobal(const dna3::Fragment& fragment,
                                                                             const pma::PolyAllocator<char>& alloc) {
    return pidToFormatIdx(meshOrderOf(fragment, Format::DNA, alloc), alloc);
}

std::uint16_t numDNAExportMeshes(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    return static_cast<std::uint16_t>(meshOrderOf(fragment, Format::DNA, alloc).size());
}

void dna3JointBehaviorMetadataToDNA(const dna3::Fragment& fragment,
                                    dna::JointBehaviorMetadataWriter& writer,
                                    DNALayersWritten& written,
                                    const pma::PolyAllocator<char>& alloc) {
    // A joint the list does not number refuses the definition.
    const auto jointOrder = jointOrderOf(fragment, Format::DNA, alloc);
    const auto jointFmtIdx = pidToFormatIdx(jointOrder, alloc);
    impl::sizeLegacyTable<std::uint16_t>(jointOrder.size(), [&](std::uint16_t last) {
        writer.setJointTranslationRepresentation(last, dna::TranslationRepresentation::Vector);
    });
    for (n2io::UnitId chunk = 0u; chunk < chunkSpanOf(fragment); ++chunk) {
        const auto joints = fragment.joints(chunk);
        const auto tags = joints.neutralRotationAttributes();
        const auto ids = joints.ids();
        for (std::uint32_t i = 0; i < ids.length(); ++i) {
            const auto fIt = jointFmtIdx.find(ids[i]);
            if (fIt == jointFmtIdx.end()) {
                continue;
            }
            const std::uint16_t global = fIt->second;
            const auto rotation = rotationRepFromDNA3(entryAt(tags, i, dna3::JointAttribute4{}));
            writer.setJointTranslationRepresentation(global, dna::TranslationRepresentation::Vector);
            writer.setJointRotationRepresentation(global, rotation);
            writer.setJointScaleRepresentation(global, dna::ScaleRepresentation::Vector);
            if (rotation != dna::RotationRepresentation::EulerAngles) {
                written.jointBehaviorMetadata = true;
            }
        }
    }
}

impl::String jointNameFromControlName(const char* data, std::size_t len, const pma::PolyAllocator<char>& alloc) {
    std::size_t dot = len;
    for (std::size_t i = len; i-- > 0;) {
        if (data[i] == '.') {
            dot = i;
            break;
        }
    }
    if (dot == len)
        return impl::makeString(alloc);
    return impl::makeString(data, dot, alloc);
}

std::array<const char*, 4> rotationChannelSuffixesQuat() {
    return {{".qx", ".qy", ".qz", ".qw"}};
}

std::array<const char*, 4> rotationChannelSuffixesEuler() {
    return {{".x", ".y", ".z", ".w"}};
}

std::array<const char*, 3> translationChannelSuffixes() {
    return {{".tx", ".ty", ".tz"}};
}

std::array<const char*, 3> rotationChannelSuffixesEulerNamed() {
    return {{".rx", ".ry", ".rz"}};
}

std::array<const char*, 3> scaleChannelSuffixes() {
    return {{".sx", ".sy", ".sz"}};
}

static bool suffixIs(const char* data, std::size_t len, std::size_t dot, const char* suffix) {
    const std::size_t suffixLen = len - dot;
    return suffixLen == std::strlen(suffix) && std::memcmp(data + dot, suffix, suffixLen) == 0;
}

static std::size_t lastDot(const char* data, std::size_t len) {
    for (std::size_t i = len; i-- > 0;) {
        if (data[i] == '.') {
            return i;
        }
    }
    return len;
}

dna3::JointAttribute jointAttributeOfControlName(const char* data, std::size_t len) {
    const std::size_t dot = lastDot(data, len);
    if (dot == len) {
        return dna3::JointAttribute::Invalid;
    }
    static const dna3::JointAttribute kTranslation[] = {dna3::JointAttribute::TranslationX,
                                                        dna3::JointAttribute::TranslationY,
                                                        dna3::JointAttribute::TranslationZ};
    static const dna3::JointAttribute kScale[] = {dna3::JointAttribute::ScaleX,
                                                  dna3::JointAttribute::ScaleY,
                                                  dna3::JointAttribute::ScaleZ};
    for (std::size_t c = 0; c < 3u; ++c) {
        if (suffixIs(data, len, dot, translationChannelSuffixes()[c])) {
            return kTranslation[c];
        }
        if (suffixIs(data, len, dot, scaleChannelSuffixes()[c])) {
            return kScale[c];
        }
        if (suffixIs(data, len, dot, rotationChannelSuffixesEulerNamed()[c]) ||
            suffixIs(data, len, dot, rotationChannelSuffixesEuler()[c])) {
            return componentAttribute(dna3::JointAttribute::EulerX, static_cast<std::uint32_t>(c), 3u);
        }
    }
    for (std::size_t c = 0; c < 4u; ++c) {
        if (suffixIs(data, len, dot, rotationChannelSuffixesQuat()[c])) {
            return componentAttribute(dna3::JointAttribute::QuaternionX, static_cast<std::uint32_t>(c), 4u);
        }
    }
    if (suffixIs(data, len, dot, rotationChannelSuffixesEuler()[3])) {
        return dna3::JointAttribute::QuaternionW;
    }
    return dna3::JointAttribute::Invalid;
}

LegacyRawControls legacyRawControls(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    LegacyRawControls out{rawControlOrderOf(fragment, Format::DNA, alloc), impl::makeVec<impl::String>(alloc)};
    const ChunkLODs chunks{fragment, dna3::units::rawControlIdTable, alloc};
    out.names = namesInOrder([&](std::uint32_t chunk) { return fragment.rawControls(chunk); }, chunks, out.pids, alloc);
    const auto formatNames = readFormatNames(fragment, Format::DNA, alloc);
    for (std::size_t i = 0; i < out.pids.size(); ++i) {
        const auto it = formatNames.find(out.pids[i]);
        if (it != formatNames.end()) {
            out.names[i] = it->second;
        }
    }
    return out;
}

impl::Map<impl::String, std::uint16_t, impl::StringHash> legacyRawControlIndexOf(const LegacyRawControls& controls,
                                                                                 const pma::PolyAllocator<char>& alloc) {
    auto out = impl::makeHashed<impl::Map<impl::String, std::uint16_t, impl::StringHash>>(alloc);
    out.reserve(controls.names.size());
    for (std::size_t i = 0; i < controls.names.size(); ++i) {
        const std::uint16_t index = static_cast<std::uint16_t>(i);
        out.emplace(controls.names[i], index);
    }
    return out;
}

impl::Set<impl::String, impl::StringHash> unnumberedRawControlNames(const dna3::Fragment& fragment,
                                                                    const pma::PolyAllocator<char>& alloc) {
    auto out = impl::makeHashed<impl::Set<impl::String, impl::StringHash>>(alloc);
    const n2io::ObjectType raw[] = {dna3::objects::RawControl};
    const auto unnumbered = unnumberedObjects(fragment, Format::DNA, raw, alloc);
    const auto formatNames = readFormatNames(fragment, Format::DNA, alloc);
    forEachDefinedObject(fragment, dna3::objects::RawControl, [&](const n2io::PersistentId& id, const dna3algo::ObjectSlot& at) {
        if (unnumbered.find(id) == unnumbered.end()) {
            return true;
        }
        const auto formatName = formatNames.find(id);
        if (formatName != formatNames.end()) {
            out.insert(formatName->second);
            return true;
        }
        const auto names = fragment.rawControls(at.unit).names();
        if (at.slot < names.length() && names[at.slot].length() != 0u) {
            const auto name = names[at.slot];
            N2IO_IGNORE_USELESS_CAST_PUSH
            out.insert(impl::makeString(name.data(), static_cast<std::size_t>(name.length()), alloc));
            N2IO_IGNORE_USELESS_CAST_POP
        }
        return true;
    });
    return out;
}

pma::UnorderedMap<n2io::PersistentId, impl::String> legacyJointNames(const dna3::Fragment& fragment,
                                                                     const pma::PolyAllocator<char>& alloc) {
    const auto formatNames = readFormatNames(fragment, Format::DNA, alloc);
    auto out = impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, impl::String>>(alloc);
    for (n2io::UnitId chunk = 0u; chunk < chunkSpanOf(fragment); ++chunk) {
        const auto ids = fragment.joints(chunk).ids();
        const auto names = fragment.joints(chunk).names();
        const std::uint32_t n = static_cast<std::uint32_t>(std::min(ids.length(), names.length()));
        for (std::uint32_t i = 0; i < n; ++i) {
            const auto ov = formatNames.find(ids[i]);
            const auto nm = names[i];
            N2IO_IGNORE_USELESS_CAST_PUSH
            const impl::String name =
                ov != formatNames.end() ? ov->second : impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
            N2IO_IGNORE_USELESS_CAST_POP
            const auto held = out.find(ids[i]);
            if (held == out.end()) {
                out.emplace(ids[i], name);
            } else {
                held->second = name;
            }
        }
    }
    return out;
}

pma::Vector<ControlDriver> controlDriversOf(const pma::Vector<impl::String>& names,
                                            const impl::Map<impl::String, n2io::PersistentId, impl::StringHash>& jointPidOfName,
                                            const pma::PolyAllocator<char>& alloc) {
    auto out = impl::makeVec<ControlDriver>(alloc);
    out.resize(names.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto jn = jointNameFromControlName(names[i].data(), names[i].size(), alloc);
        if (jn.empty())
            continue;
        const auto it = jointPidOfName.find(jn);
        if (it == jointPidOfName.end())
            continue;
        out[i] = ControlDriver(it->second, jointAttributeOfControlName(names[i].data(), names[i].size()));
    }
    return out;
}

pma::Vector<ControlDriver> buildControlDrivers(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    auto jointPidOfName = impl::makeHashed<impl::Map<impl::String, n2io::PersistentId, impl::StringHash>>(alloc);
    {
        const auto jointNames = legacyJointNames(fragment, alloc);
        ChunkLODs{fragment, dna3::units::jointIdTable, alloc}.visitChunks([&](n2io::UnitId chunk) {
            const auto ids = fragment.joints(chunk).ids();
            for (std::uint32_t i = 0; i < ids.length(); ++i) {
                const auto nameAt = jointNames.find(ids[i]);
                if (nameAt != jointNames.end()) {
                    jointPidOfName[nameAt->second] = ids[i];  // the last chunk walked wins
                }
            }
            return true;
        });
    }
    return controlDriversOf(legacyRawControls(fragment, alloc).names, jointPidOfName, alloc);
}

// The words a fitting entry names a vertex count's source in.
const char* numVerticesSourceText(NumVerticesSource source) {
    switch (source) {
    case NumVerticesSource::Positions:
        return "its positions'";
    case NumVerticesSource::SkinWeights:
        return "its skin weights'";
    case NumVerticesSource::TargetIndices:
        return "its blend-shape targets' greatest vertex index + 1, a lower bound";
    case NumVerticesSource::WidestLength:
        return "the widest a count holds, one short of its blend-shape targets' greatest vertex index + 1, a lower bound";
    case NumVerticesSource::None:
        break;
    }
    return "none stated";
}

const char* verticesWord(std::uint64_t numVertices) {
    return numVertices == 1u ? "vertex" : "vertices";
}

bool dnaGeometryToDNA3(const dna::GeometryReader& reader,
                       const dna::DefinitionReader& defReader,
                       std::uint16_t numLODs,
                       dna3::Fragment& fragment,
                       Report& report,
                       const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH

    // Read-only lookups go through the const view: the mutable typed accessors
    // auto-create units, stranding empty units at every queried LOD.
    const dna3::Fragment& cfrag = fragment;
    const std::uint32_t kTotalLods = numLODs + 1u;
    const ChunkLODs meshChunks{cfrag, dna3::units::meshIdTable, alloc};
    if (!meshChunks.everyLODHasOwnChunk()) {
        return passRefused("dnaGeometryToDNA3", "finding each LOD's own chunk for its meshes");
    }

    const std::uint16_t numDNAMeshes = defReader.getMeshCount();
    const std::uint16_t numDNAJoints = defReader.getJointCount();
    // DNA global joint idx -> DNA3 PID: name matches first, leftovers by
    // ordinal (the pairing) - joints the formats name differently still
    // resolve to their paired row on merge.
    const auto jointGlobalToPid = resolveExistingPids(
        cfrag,
        Format::DNA,
        dna3::objects::Joint,
        [&](std::uint32_t L) { return cfrag.joints(L); },
        numDNAJoints,
        [&](std::uint16_t i) { return defReader.getJointName(i); },
        alloc);
    const auto channelGlobalToPid = dnaBlendShapeChannelPids(defReader, cfrag, alloc);
    pma::Vector<MeshNumVertices> numVerticesPerMesh(numDNAMeshes, MeshNumVertices{0u, NumVerticesSource::None}, alloc);
    for (std::uint16_t m = 0; m < numDNAMeshes; ++m)
        numVerticesPerMesh[m] = numVerticesOf(reader, m);

    // Populate MeshGeometry / MeshSkin / BlendShapeTargets in DECLARATION
    // order across units, LODs inner: n2io lays units out in decl order, so
    // filling each unit fully before the next makes every grow a tail-append.
    // Interleaving units per-LOD re-shifts large already-populated buffers.

    // Per-LOD slot resolution, computed once and reused by every unit pass.
    pma::Vector<std::uint32_t> numSlotsPerLOD(kTotalLods, 0u, alloc);
    auto lodSlotToDNAMesh = impl::makeVec<pma::Vector<std::int32_t>>(alloc);
    lodSlotToDNAMesh.resize(kTotalLods);
    auto lodSlotToMeshPid = impl::makeVec<pma::Vector<n2io::PersistentId>>(alloc);
    lodSlotToMeshPid.resize(kTotalLods);
    // How many of a LOD's meshes DNA carries. Each takes a skin entry and,
    // with targets, a blend-shape target entry: dense, in slot order, read by
    // the owner cell, where a geometry sits at its mesh's slot. A LOD where
    // DNA carries no mesh takes neither unit.
    pma::Vector<std::uint32_t> numDNAMeshesPerLOD(kTotalLods, 0u, alloc);
    // Attach DNA geometry only to DNA rows: the DNA-recorded mesh list is
    // the DNA-g -> pid mapping, so a merged-in RDF twin (same name, other
    // pid) never captures it.
    const auto dnaMeshRank = pidToFormatIdx(meshOrderOf(cfrag, Format::DNA, alloc), alloc);
    for (std::uint32_t L = 0; L < kTotalLods; ++L) {
        const auto meshIds = cfrag.meshes(meshChunks.ownChunkOf(L)).ids();
        const std::uint32_t numSlots = static_cast<std::uint32_t>(meshIds.length());
        numSlotsPerLOD[L] = numSlots;
        auto& slotToDNAMesh = lodSlotToDNAMesh[L];
        auto& slotToMeshPid = lodSlotToMeshPid[L];
        slotToDNAMesh.assign(numSlots, -1);
        slotToMeshPid.resize(numSlots);
        for (std::uint32_t slot = 0; slot < numSlots; ++slot) {
            const auto it = dnaMeshRank.find(meshIds[slot]);
            if (it != dnaMeshRank.end() && it->second < numDNAMeshes) {
                slotToDNAMesh[slot] = static_cast<std::int32_t>(it->second);
                ++numDNAMeshesPerLOD[L];
            }
            // Snapshot the mesh PID: the meshIds Buffer becomes stale once we
            // cross into other units.
            slotToMeshPid[slot] = meshIds[slot];
        }
    }

    // Legacy DNA names its one UV channel nothing: the rig's one UVSet is
    // "uv0", its index, assigned once a DNA mesh carries the channel (a
    // UVSet already so named is reused), and every UV-bearing mesh lists it.
    n2io::PersistentId uv0;
    {
        bool uvBearing = false;
        for (std::uint16_t m = 0; m < numDNAMeshes && !uvBearing; ++m)
            uvBearing =
                reader.getVertexTextureCoordinateUs(m).size() != 0u && reader.getVertexTextureCoordinateVs(m).size() != 0u;
        if (uvBearing) {
            const auto setIds = cfrag.uvSets().ids();
            const auto setNames = cfrag.uvSets().names();
            const std::uint32_t named = static_cast<std::uint32_t>(std::min(setIds.length(), setNames.length()));
            for (std::uint32_t s = 0; s < named && uv0 == n2io::PersistentId{}; ++s) {
                const auto nm = setNames[s];
                if (isRestoredUVSetName(nm))
                    uv0 = setIds[s];
            }
            if (uv0 == n2io::PersistentId{}) {
                const n2io::LengthType slot = setIds.length();
                // `names` is parallel to the slot map: the grow opens its slot.
                if (!fragment.uvSets().ids().resize(slot + 1u)) {
                    return passRefused("dnaGeometryToDNA3", "assigning the uv0 UVSet's id");
                }
                uv0 = fragment.uvSets().ids()[slot];
                if (!writeStringToBuffer(fragment.uvSets().names()[slot], kRestoredUVSetName, kRestoredUVSetNameLength)) {
                    return passRefused("dnaGeometryToDNA3", "authoring the uv0 UVSet's name");
                }
            }
        }
    }
    // The mesh lists of the layout, skin and target entries: "mesh M N of T"
    // each, "mesh M N past T" for N past a bound T, "mesh M S to W" for a
    // cap raised from S to W.
    auto layoutsPast = impl::makeString("", 0u, alloc);
    auto influencesPast = impl::makeString("", 0u, alloc);
    auto influenceCapsRaised = impl::makeString("", 0u, alloc);
    auto targetsPast = impl::makeString("", 0u, alloc);
    for (std::uint32_t L = 0; L < kTotalLods; ++L) {
        const std::uint32_t numSlots = numSlotsPerLOD[L];
        if (numSlots == 0u)
            continue;
        const auto& slotToDNAMesh = lodSlotToDNAMesh[L];
        const auto& slotToMeshPid = lodSlotToMeshPid[L];
        auto geomProxies = fragment.meshGeometries(meshChunks.ownChunkOf(L)).geometries();
        if (!geomProxies.resize(numSlots)) {
            return passRefused("dnaGeometryToDNA3", "shaping a LOD's mesh geometries");
        }
        for (std::uint32_t slot = 0; slot < numSlots; ++slot) {
            if (slotToDNAMesh[slot] < 0)
                continue;
            const std::uint16_t dnaMeshIdx = static_cast<std::uint16_t>(slotToDNAMesh[slot]);
            auto vg = geomProxies[slot];
            vg.meshId() = slotToMeshPid[slot];

            // The legacy planar components zip into vector records: one pass
            // per pool over the bulk views. The legacy writer fills the
            // components from one vector array, but the file carries them as
            // independently serialized arrays and its reader asserts only;
            // unequal lengths zip the shortest, the entries past it one Loss
            // entry.
            auto zipVec3 = [dnaMeshIdx, &report](n2io::Buffer<tdm::fvec3> dst,
                                                 const char* pool,
                                                 av::ConstArrayView<float> xs,
                                                 av::ConstArrayView<float> ys,
                                                 av::ConstArrayView<float> zs) {
                const std::size_t n = zippedLengthOf(xs, ys, zs);
                if (n != xs.size() || n != ys.size() || n != zs.size()) {
                    char note[224];
                    std::snprintf(note,
                                  sizeof(note),
                                  "mesh %u %s: malformed DNA - the components carry %zu / %zu / %zu entries; zipped to the "
                                  "shortest, %zu entries dropped",
                                  dnaMeshIdx,
                                  pool,
                                  xs.size(),
                                  ys.size(),
                                  zs.size(),
                                  xs.size() + ys.size() + zs.size() - 3u * n);
                    addNote(report, Report::Code::MeshComponentListsSizedApart, note);
                }
                if (!dst.resize(static_cast<n2io::LengthType>(n))) {
                    return false;
                }
                for (std::uint32_t i = 0; i < n; ++i)
                    dst[i] = tdm::fvec3{xs[i], ys[i], zs[i]};
                return true;
            };
            if (!zipVec3(vg.positions(),
                         "position",
                         reader.getVertexPositionXs(dnaMeshIdx),
                         reader.getVertexPositionYs(dnaMeshIdx),
                         reader.getVertexPositionZs(dnaMeshIdx))) {
                return passRefused("dnaGeometryToDNA3", "shaping a mesh's positions");
            }
            if (!zipVec3(vg.normals(),
                         "normal",
                         reader.getVertexNormalXs(dnaMeshIdx),
                         reader.getVertexNormalYs(dnaMeshIdx),
                         reader.getVertexNormalZs(dnaMeshIdx))) {
                return passRefused("dnaGeometryToDNA3", "shaping a mesh's normals");
            }
            {
                const auto us = reader.getVertexTextureCoordinateUs(dnaMeshIdx);
                const auto vs = reader.getVertexTextureCoordinateVs(dnaMeshIdx);
                const std::size_t n = std::min(us.size(), vs.size());
                if (n != us.size() || n != vs.size()) {
                    char note[224];
                    std::snprintf(note,
                                  sizeof(note),
                                  "mesh %u uv: malformed DNA - the components carry %zu / %zu entries; zipped to the "
                                  "shortest, %zu entries dropped",
                                  dnaMeshIdx,
                                  us.size(),
                                  vs.size(),
                                  us.size() + vs.size() - 2u * n);
                    addNote(report, Report::Code::MeshComponentListsSizedApart, note);
                }
                // The legacy channel is the mesh's one set; a mesh without UVs
                // stores no set.
                if (n != 0u) {
                    if (!vg.uvSetIds().resize(1u)) {
                        return passRefused("dnaGeometryToDNA3", "shaping a mesh's UV set list");
                    }
                    vg.uvSetIds()[0] = uv0;
                    if (!vg.uvs().resize(1u)) {
                        return passRefused("dnaGeometryToDNA3", "shaping a mesh's UV pools");
                    }
                    auto uvs = vg.uvs()[0];
                    if (!uvs.resize(static_cast<n2io::LengthType>(n))) {
                        return passRefused("dnaGeometryToDNA3", "shaping a mesh's UVs");
                    }
                    for (std::uint32_t i = 0; i < n; ++i)
                        uvs[i] = tdm::fvec2{us[i], vs[i]};
                }
            }

            const auto layoutPos = reader.getVertexLayoutPositionIndices(dnaMeshIdx);
            const auto layoutTex = reader.getVertexLayoutTextureCoordinateIndices(dnaMeshIdx);
            const auto layoutNrm = reader.getVertexLayoutNormalIndices(dnaMeshIdx);
            auto layouts = vg.vertexLayouts();
            if (!layouts.resize(static_cast<n2io::LengthType>(layoutPos.size()))) {
                return passRefused("dnaGeometryToDNA3", "shaping a mesh's vertex layouts");
            }
            std::size_t numLayoutsPast = 0u;
            for (std::uint32_t i = 0; i < layoutPos.size(); ++i) {
                layouts[i] = dna3::VertexLayout{layoutPos[i], layoutTex[i], layoutNrm[i]};
                numLayoutsPast += layoutPos[i] >= numVerticesPerMesh[dnaMeshIdx].numVertices ? 1u : 0u;
            }
            if (numLayoutsPast != 0u) {
                tallyMesh(layoutsPast, dnaMeshIdx, numLayoutsPast, "of", layoutPos.size());
            }
            // The import gate holds the other two lists to the position
            // list's length at least; their entries past it are no layout's.
            if (layoutTex.size() != layoutPos.size() || layoutNrm.size() != layoutPos.size()) {
                char note[224];
                std::snprintf(note,
                              sizeof(note),
                              "mesh %u vertex layout: malformed DNA - the index lists carry %zu / %zu / %zu entries; zipped to "
                              "the position list, %zu entries dropped",
                              dnaMeshIdx,
                              layoutPos.size(),
                              layoutTex.size(),
                              layoutNrm.size(),
                              layoutTex.size() + layoutNrm.size() - 2u * layoutPos.size());
                addNote(report, Report::Code::MeshComponentListsSizedApart, note);
            }

            const std::uint32_t numFaces = reader.getFaceCount(dnaMeshIdx);

            // Compressed-sparse faces: pre-pass the total index count so each
            // column is sized in a single resize; per-face nested resize is
            // O(faces^2) in cross-unit shifts, this is O(indices).
            std::uint64_t totalFaceIndices = 0;
            for (std::uint32_t f = 0; f < numFaces; ++f)
                totalFaceIndices += reader.getFaceVertexLayoutIndices(dnaMeshIdx, f).size();
            if (!poolOffsetWidthGate({"dnaGeometryToDNA3", "faces", "mesh", "vertex layout indices", "a face offset"},
                                     dnaMeshIdx,
                                     totalFaceIndices)) {
                return false;
            }

            auto faceOffsets = vg.faceOffsets();
            auto faceLengths = vg.faceLengths();
            auto faceIndices = vg.faceVertexLayoutIndices();
            if (!faceOffsets.resize(static_cast<n2io::LengthType>(numFaces))) {
                return passRefused("dnaGeometryToDNA3", "shaping a mesh's face offsets");
            }
            if (!faceLengths.resize(static_cast<n2io::LengthType>(numFaces))) {
                return passRefused("dnaGeometryToDNA3", "shaping a mesh's face lengths");
            }
            if (!faceIndices.resize(static_cast<n2io::LengthType>(totalFaceIndices))) {
                return passRefused("dnaGeometryToDNA3", "shaping a mesh's face indices");
            }

            // data() of the three lists is held across the loop - nothing from
            // their judged resizes to its end resizes a handle: the measured
            // exception to n2io's rule against caching it.
            auto* const offsets = faceOffsets.data();
            auto* const lengths = faceLengths.data();
            auto* const indices = faceIndices.data();
            std::uint32_t faceCursor = 0;
            for (std::uint32_t f = 0; f < numFaces; ++f) {
                const auto fi = reader.getFaceVertexLayoutIndices(dnaMeshIdx, f);
                const std::uint32_t n = static_cast<std::uint32_t>(fi.size());
                // The lengths summed into the judged length are these.
                assert(n <= totalFaceIndices - faceCursor);
                offsets[f] = faceCursor;
                lengths[f] = n;
                if (n != 0u) {
                    std::memcpy(indices + faceCursor, fi.data(), n * sizeof(*indices));
                }
                faceCursor += n;
            }
        }
    }

    // An RDF imported ahead of this merge: by its mesh index, the cap it
    // stored of a mesh DNA pairs and the cap this merge stores there.
    auto rdfMeshOrder = impl::makeVec<n2io::PersistentId>(alloc);
    tryReadFormatOrder(cfrag, Format::RDF, dna3::objects::Mesh, rdfMeshOrder);
    const auto rdfMeshRank = pidToFormatIdx(rdfMeshOrder, alloc);
    pma::Vector<std::pair<std::uint32_t, std::uint32_t>> rdfInfluenceCaps(rdfMeshOrder.size(), std::make_pair(0u, 0u), alloc);

    // The declared counts of every DNA mesh, a paired row's included: the
    // vertex count numVerticesOf's, the others read from the geometry rows
    // just authored, so a count and its payload cannot disagree, and from
    // DNA's own maximum influences per vertex, which the skin pass raises
    // to its widest stored span. A mesh only RDF describes keeps RDF's
    // counts. The geometry pass writes no blend-shape channel count.
    for (std::uint32_t L = 0; L < kTotalLods; ++L) {
        const std::uint32_t numSlots = numSlotsPerLOD[L];
        if (numSlots == 0u)
            continue;
        const auto& slotToDNAMesh = lodSlotToDNAMesh[L];
        if (!fragment.meshes(meshChunks.ownChunkOf(L)).numVertices().resize(numSlots)) {
            return passRefused("dnaGeometryToDNA3", "shaping a LOD's mesh vertex counts");
        }
        if (!fragment.meshes(meshChunks.ownChunkOf(L)).numUVs().resize(numSlots)) {
            return passRefused("dnaGeometryToDNA3", "shaping a LOD's mesh UV counts");
        }
        if (!fragment.meshes(meshChunks.ownChunkOf(L)).numFaces().resize(numSlots)) {
            return passRefused("dnaGeometryToDNA3", "shaping a LOD's mesh face counts");
        }
        if (!fragment.meshes(meshChunks.ownChunkOf(L)).maxInfluencesPerVertex().resize(numSlots)) {
            return passRefused("dnaGeometryToDNA3", "shaping a LOD's mesh influence caps");
        }
        auto meshes = fragment.meshes(meshChunks.ownChunkOf(L));
        auto numVertices = meshes.numVertices();
        auto numUVs = meshes.numUVs();
        auto numFaces = meshes.numFaces();
        auto maxInfluences = meshes.maxInfluencesPerVertex();
        const auto rows = cfrag.meshGeometries(meshChunks.ownChunkOf(L)).geometries();
        for (std::uint32_t slot = 0; slot < numSlots; ++slot) {
            if (slotToDNAMesh[slot] < 0)
                continue;
            const std::uint16_t dnaMeshIdx = static_cast<std::uint16_t>(slotToDNAMesh[slot]);
            const auto row = rows[slot];
            const auto pools = row.uvs();
            const MeshNumVertices& vertices = numVerticesPerMesh[dnaMeshIdx];
            const MeshTopology stored{numVertices[slot], numUVs[slot], numFaces[slot], maxInfluences[slot], 0u};
            const MeshTopology stated =
                dnaMeshTopology(MeshTopology{vertices.numVertices,
                                             pools.length() != 0u ? static_cast<std::uint32_t>(pools[0].length()) : 0u,
                                             static_cast<std::uint32_t>(row.faceLengths().length()),
                                             reader.getMaximumInfluencePerVertex(dnaMeshIdx),
                                             0u},
                                vertices.source,
                                stored);
            if (vertices.source == NumVerticesSource::TargetIndices || vertices.source == NumVerticesSource::WidestLength) {
                char note[224];
                std::snprintf(note,
                              sizeof(note),
                              "mesh %u: no positions and no skin weights - the vertex count %u is %s",
                              dnaMeshIdx,
                              vertices.numVertices,
                              numVerticesSourceText(vertices.source));
                addNote(report, Report::Code::MeshComponentListsSizedApart, note);
            }
            const auto rdfRank = rdfMeshRank.find(lodSlotToMeshPid[L][slot]);
            if (rdfRank != rdfMeshRank.end()) {
                rdfInfluenceCaps[rdfRank->second] = std::make_pair(stored.maxInfluencesPerVertex, stated.maxInfluencesPerVertex);
            }
            numVertices[slot] = stated.numVertices;
            numUVs[slot] = stated.numUVs;
            numFaces[slot] = stated.numFaces;
            maxInfluences[slot] = stated.maxInfluencesPerVertex;
        }
    }

    // A held influence naming a joint DNA's list does not number is no
    // influence of the file: it keeps its place in its vertex's list, DNA's
    // taking the others in turn.
    const n2io::ObjectType skinned[] = {dna3::objects::Joint};
    const auto unnumberedJoints = unnumberedObjects(cfrag, Format::DNA, skinned, alloc);
    struct HeldInfluence {
        n2io::PersistentId mesh;
        std::uint32_t vertex;
        std::uint32_t position;
        n2io::PersistentId joint;
        float weight;
    };
    auto heldInfluences = impl::makeVec<HeldInfluence>(alloc);
    auto heldOf = impl::makeHashed<impl::PidIndexMap>(alloc);
    for (std::uint32_t L = 0; L < kTotalLods; ++L) {
        const std::uint32_t numSlots = numSlotsPerLOD[L];
        if (numDNAMeshesPerLOD[L] == 0u)
            continue;
        const auto& slotToDNAMesh = lodSlotToDNAMesh[L];
        const auto& slotToMeshPid = lodSlotToMeshPid[L];
        heldInfluences.clear();
        heldOf.clear();
        const auto storedSkins = cfrag.meshSkins(meshChunks.ownChunkOf(L)).skins();
        for (n2io::LengthType i = 0; !unnumberedJoints.empty() && i < storedSkins.length(); ++i) {
            const auto stored = storedSkins[i];
            const auto storedOffsets = stored.influenceOffsets();
            const auto storedLengths = stored.influenceLengths();
            const auto storedWeights = stored.weights();
            const auto storedJoints = stored.jointIds();
            const n2io::LengthType numStoredVertices = std::min(storedOffsets.length(), storedLengths.length());
            const n2io::LengthType pool = std::min(storedWeights.length(), storedJoints.length());
            const std::size_t first = heldInfluences.size();
            for (std::uint32_t v = 0; v < numStoredVertices; ++v) {
                for (std::uint32_t k = 0; k < storedLengths[v] && n2io::LengthType{storedOffsets[v]} + k < pool; ++k) {
                    const n2io::LengthType at = n2io::LengthType{storedOffsets[v]} + k;
                    if (unnumberedJoints.count(storedJoints[at]) != 0u) {
                        heldInfluences.push_back(HeldInfluence{stored.meshId(), v, k, storedJoints[at], storedWeights[at]});
                    }
                }
            }
            if (heldInfluences.size() != first) {
                const n2io::PersistentId mesh = stored.meshId();
                const std::uint32_t firstHeld = static_cast<std::uint32_t>(first);
                heldOf.emplace(mesh, firstHeld);
            }
        }
        // A skin is optional: a mesh with no skin weights and no held
        // influence has no entry at all.
        auto skinnedSlots = impl::makeVec<std::uint32_t>(alloc);
        for (std::uint32_t slot = 0; slot < numSlots; ++slot) {
            if (slotToDNAMesh[slot] < 0)
                continue;
            const std::uint16_t dnaMeshIdx = static_cast<std::uint16_t>(slotToDNAMesh[slot]);
            if (reader.getSkinWeightsCount(dnaMeshIdx) != 0u || heldOf.find(slotToMeshPid[slot]) != heldOf.end())
                skinnedSlots.push_back(slot);
        }
        auto skinProxies = fragment.meshSkins(meshChunks.ownChunkOf(L)).skins();
        if (!skinProxies.resize(static_cast<n2io::LengthType>(skinnedSlots.size()))) {
            return passRefused("dnaGeometryToDNA3", "shaping a LOD's mesh skins");
        }
        std::uint32_t entry = 0;
        for (const std::uint32_t slot : skinnedSlots) {
            const std::uint16_t dnaMeshIdx = static_cast<std::uint16_t>(slotToDNAMesh[slot]);
            auto sk = skinProxies[entry++];
            sk.meshId() = slotToMeshPid[slot];

            // A skin DNA holds is fitted to the mesh's vertex count: the
            // vertices past the count dropped, those past the skin given no
            // influence. Only the positions' count can differ from a held
            // skin's.
            const auto heldAt = heldOf.find(slotToMeshPid[slot]);
            std::size_t nextHeld = heldAt == heldOf.end() ? heldInfluences.size() : heldAt->second;
            const auto heldOfVertex = [&](std::size_t h, std::uint32_t v) {
                return h < heldInfluences.size() && heldInfluences[h].mesh == slotToMeshPid[slot] &&
                       heldInfluences[h].vertex == v;
            };
            const std::uint32_t numSkinVertices = reader.getSkinWeightsCount(dnaMeshIdx);
            const MeshNumVertices& vertices = numVerticesPerMesh[dnaMeshIdx];
            const std::uint32_t numVertices = vertices.numVertices;
            const std::uint32_t numHeldVertices = std::min(numSkinVertices, numVertices);
            if (numSkinVertices > numVertices) {
                const std::uint32_t numDroppedVertices = numSkinVertices - numVertices;
                char note[384];
                std::snprintf(note,
                              sizeof(note),
                              "mesh %u skin: malformed DNA - the skin weights state %u vertices, the vertex count %u (%s); "
                              "the %u %s past the count dropped",
                              dnaMeshIdx,
                              numSkinVertices,
                              numVertices,
                              numVerticesSourceText(vertices.source),
                              numDroppedVertices,
                              verticesWord(numDroppedVertices));
                addNote(report, Report::Code::MeshComponentListsSizedApart, note);
            } else if (numSkinVertices < numVertices) {
                const std::uint32_t numUninfluencedVertices = numVertices - numSkinVertices;
                char note[384];
                std::snprintf(note,
                              sizeof(note),
                              "mesh %u skin: the skin weights stop at vertex %u of the vertex count %u (%s), as the DNA writer "
                              "leaves out trailing vertices given no weights; the %u %s past them given no influence",
                              dnaMeshIdx,
                              numSkinVertices,
                              numVertices,
                              numVerticesSourceText(vertices.source),
                              numUninfluencedVertices,
                              verticesWord(numUninfluencedVertices));
                addNote(report, Report::Code::MeshComponentListsSizedApart, note);
            }

            // Pre-pass total influences: single resize per pool, O(influences)
            // not O(V^2).
            std::uint64_t totalInfluences = 0;
            for (std::uint32_t v = 0; v < numHeldVertices; ++v)
                totalInfluences += reader.getSkinWeightsValues(dnaMeshIdx, v).size();
            for (std::size_t h = nextHeld; h < heldInfluences.size() && heldInfluences[h].mesh == slotToMeshPid[slot]; ++h)
                totalInfluences += heldInfluences[h].vertex < numVertices ? 1u : 0u;
            if (!poolOffsetWidthGate({"dnaGeometryToDNA3", "vertices", "mesh", "skin weights", "an influence offset"},
                                     dnaMeshIdx,
                                     totalInfluences)) {
                return false;
            }

            auto offsets = sk.influenceOffsets();
            auto lengths = sk.influenceLengths();
            auto weights = sk.weights();
            auto joints = sk.jointIds();
            if (!offsets.resize(static_cast<n2io::LengthType>(numVertices))) {
                return passRefused("dnaGeometryToDNA3", "shaping a mesh's influence offsets");
            }
            if (!lengths.resize(static_cast<n2io::LengthType>(numVertices))) {
                return passRefused("dnaGeometryToDNA3", "shaping a mesh's influence lengths");
            }
            if (!weights.resize(static_cast<n2io::LengthType>(totalInfluences))) {
                return passRefused("dnaGeometryToDNA3", "shaping a mesh's skin weights");
            }
            if (!joints.resize(static_cast<n2io::LengthType>(totalInfluences))) {
                return passRefused("dnaGeometryToDNA3", "shaping a mesh's skin joints");
            }

            // data() of the offsets, lengths and weights is held across the
            // loop as the faces' is; the joints are ids and go through their
            // handle.
            auto* const influenceOffsets = offsets.data();
            auto* const influenceLengths = lengths.data();
            auto* const influenceWeights = weights.data();
            std::uint32_t cursor = 0;
            std::size_t numInfluencesPast = 0u;
            // The widest span stored, a held influence's place included: the
            // cap is judged against it.
            std::uint32_t widest = 0u;
            for (std::uint32_t v = 0; v < numVertices; ++v) {
                const bool stated = v < numHeldVertices;
                const auto vals =
                    stated ? reader.getSkinWeightsValues(dnaMeshIdx, v) : decltype(reader.getSkinWeightsValues(0u, 0u)){};
                const auto jnts = stated ? reader.getSkinWeightsJointIndices(dnaMeshIdx, v)
                                         : decltype(reader.getSkinWeightsJointIndices(0u, 0u)){};
                const std::uint32_t n = static_cast<std::uint32_t>(vals.size());
                // The lengths summed into the judged length are these.
                assert(n <= totalInfluences - cursor);
                influenceOffsets[v] = cursor;
                if (!heldOfVertex(nextHeld, v)) {
                    influenceLengths[v] = n;
                    widest = std::max(widest, n);
                    if (n != 0u) {
                        std::memcpy(influenceWeights + cursor, vals.data(), n * sizeof(*influenceWeights));
                    }
                    for (std::uint32_t k = 0; k < n; ++k) {
                        const bool listed = k < jnts.size() && jnts[k] < jointGlobalToPid.size();
                        joints[cursor + k] = listed ? jointGlobalToPid[jnts[k]] : n2io::PersistentId{};
                        numInfluencesPast += listed ? 0u : 1u;
                    }
                    cursor += n;
                    continue;
                }
                std::uint32_t k = 0;
                for (std::uint32_t at = 0; k < n || heldOfVertex(nextHeld, v); ++at) {
                    if (heldOfVertex(nextHeld, v) && (heldInfluences[nextHeld].position <= at || k == n)) {
                        influenceWeights[cursor] = heldInfluences[nextHeld].weight;
                        joints[cursor] = heldInfluences[nextHeld].joint;
                        ++nextHeld;
                    } else {
                        influenceWeights[cursor] = vals[k];
                        const bool listed = k < jnts.size() && jnts[k] < jointGlobalToPid.size();
                        joints[cursor] = listed ? jointGlobalToPid[jnts[k]] : n2io::PersistentId{};
                        numInfluencesPast += listed ? 0u : 1u;
                        ++k;
                    }
                    ++cursor;
                }
                influenceLengths[v] = cursor - influenceOffsets[v];
                widest = std::max(widest, cursor - influenceOffsets[v]);
            }
            if (numInfluencesPast != 0u) {
                tallyMesh(influencesPast, dnaMeshIdx, numInfluencesPast, "of", static_cast<std::size_t>(totalInfluences));
            }
            const std::uint32_t statedCap = reader.getMaximumInfluencePerVertex(dnaMeshIdx);
            const std::uint32_t cap = storedInfluenceCap(statedCap, widest);
            if (cap != statedCap) {
                fragment.meshes(meshChunks.ownChunkOf(L)).maxInfluencesPerVertex()[slot] = cap;
                tallyMesh(influenceCapsRaised, dnaMeshIdx, statedCap, "to", cap);
                const auto rdfRank = rdfMeshRank.find(slotToMeshPid[slot]);
                if (rdfRank != rdfMeshRank.end()) {
                    rdfInfluenceCaps[rdfRank->second].second = cap;
                }
            }
        }
    }
    auto rdfInfluenceCapsRaised = impl::makeString("", 0u, alloc);
    for (std::size_t g = 0; g < rdfInfluenceCaps.size(); ++g) {
        if (rdfInfluenceCaps[g].first < rdfInfluenceCaps[g].second) {
            tallyMesh(rdfInfluenceCapsRaised,
                      static_cast<std::uint16_t>(g),
                      rdfInfluenceCaps[g].first,
                      "to",
                      rdfInfluenceCaps[g].second);
        }
    }
    reportInfluenceCapsRaised(report, "RDF", rdfInfluenceCapsRaised, alloc);

    for (std::uint32_t L = 0; L < kTotalLods; ++L) {
        const std::uint32_t numSlots = numSlotsPerLOD[L];
        if (numDNAMeshesPerLOD[L] == 0u)
            continue;
        const auto& slotToDNAMesh = lodSlotToDNAMesh[L];
        const auto& slotToMeshPid = lodSlotToMeshPid[L];

        // One row per mesh: targets share flat delta pools indexed by
        // per-target (blendShapeChannelId, offset, length); one row per (mesh, target)
        // would be O(rows^2) in shifts.
        auto meshSlots = impl::makeVec<std::uint32_t>(alloc);
        // Legacy DNA orders a target's vertex indices freely; an out-of-order
        // target is sorted on import with its deltas alongside. `order` keys
        // are (vertex index << 32 | file position): the low half keeps equal
        // indices in file order.
        auto order = impl::makeVec<std::uint64_t>(alloc);
        for (std::uint32_t slot = 0; slot < numSlots; ++slot) {
            if (slotToDNAMesh[slot] < 0)
                continue;
            const std::uint16_t dnaMeshIdx = static_cast<std::uint16_t>(slotToDNAMesh[slot]);
            if (reader.getBlendShapeTargetCount(dnaMeshIdx) == 0u)
                continue;
            meshSlots.push_back(slot);
        }
        auto bsProxies = fragment.blendShapeTargets(meshChunks.ownChunkOf(L)).targets();
        if (!bsProxies.resize(static_cast<n2io::LengthType>(meshSlots.size()))) {
            return passRefused("dnaGeometryToDNA3", "shaping a LOD's blend-shape target rows");
        }
        for (std::size_t i = 0; i < meshSlots.size(); ++i) {
            const std::uint32_t slot = meshSlots[i];
            const std::uint16_t dnaMeshIdx = static_cast<std::uint16_t>(slotToDNAMesh[slot]);
            const std::uint16_t numBts = reader.getBlendShapeTargetCount(dnaMeshIdx);
            auto row = bsProxies[static_cast<std::uint32_t>(i)];
            row.meshId() = slotToMeshPid[slot];

            // A delta at a vertex index at or past the mesh's vertex count is
            // dropped. Pre-pass total deltas: single resize per pool,
            // O(deltas) not O(targets^2).
            const MeshNumVertices& vertices = numVerticesPerMesh[dnaMeshIdx];
            const std::uint32_t numVertices = vertices.numVertices;
            const auto held = [numVertices](std::uint32_t index) { return index < numVertices; };
            std::uint64_t totalDeltas = 0;
            std::uint64_t numStatedDeltas = 0;
            for (std::uint16_t bt = 0; bt < numBts; ++bt) {
                const auto vi = reader.getBlendShapeTargetVertexIndices(dnaMeshIdx, bt);
                numStatedDeltas += vi.size();
                totalDeltas += static_cast<std::uint64_t>(std::count_if(vi.begin(), vi.end(), held));
            }
            if (totalDeltas != numStatedDeltas) {
                const std::uint64_t numDroppedDeltas = numStatedDeltas - totalDeltas;
                char note[320];
                std::snprintf(note,
                              sizeof(note),
                              "mesh %u blend shape targets: malformed DNA - %llu of %llu deltas %s a vertex index at or past "
                              "%u, the mesh's vertex count (%s); dropped",
                              dnaMeshIdx,
                              static_cast<unsigned long long>(numDroppedDeltas),
                              static_cast<unsigned long long>(numStatedDeltas),
                              numDroppedDeltas == 1u ? "names" : "name",
                              numVertices,
                              numVerticesSourceText(vertices.source));
                addNote(report, Report::Code::MeshComponentListsSizedApart, note);
            }
            if (!poolOffsetWidthGate({"dnaGeometryToDNA3", "blend shape targets", "mesh", "deltas", "a target offset"},
                                     dnaMeshIdx,
                                     totalDeltas)) {
                return false;
            }

            auto blendShapeChannelIds = row.blendShapeChannelIds();
            auto tOff = row.targetOffsets();
            auto tLen = row.targetLengths();
            auto vIdx = row.vertexIndices();
            auto deltas = row.deltas();
            if (!blendShapeChannelIds.resize(static_cast<n2io::LengthType>(numBts))) {
                return passRefused("dnaGeometryToDNA3", "shaping a mesh's blend-shape channel list");
            }
            if (!tOff.resize(static_cast<n2io::LengthType>(numBts))) {
                return passRefused("dnaGeometryToDNA3", "shaping a mesh's blend-shape target offsets");
            }
            if (!tLen.resize(static_cast<n2io::LengthType>(numBts))) {
                return passRefused("dnaGeometryToDNA3", "shaping a mesh's blend-shape target lengths");
            }
            if (!vIdx.resize(static_cast<n2io::LengthType>(totalDeltas))) {
                return passRefused("dnaGeometryToDNA3", "shaping a mesh's blend-shape vertex indices");
            }
            if (!deltas.resize(static_cast<n2io::LengthType>(totalDeltas))) {
                return passRefused("dnaGeometryToDNA3", "shaping a mesh's blend-shape deltas");
            }

            std::uint32_t cursor = 0;
            std::uint16_t reorderedTargets = 0;
            std::uint16_t numLongTargets = 0;
            std::size_t numDroppedDeltaEntries = 0u;
            std::size_t numTargetsPast = 0u;
            for (std::uint16_t bt = 0; bt < numBts; ++bt) {
                const std::uint16_t channelGlobal = reader.getBlendShapeChannelIndex(dnaMeshIdx, bt);
                const bool listed = channelGlobal < channelGlobalToPid.size();
                blendShapeChannelIds[bt] = listed ? channelGlobalToPid[channelGlobal] : n2io::PersistentId{};
                numTargetsPast += listed ? 0u : 1u;
                const auto vi = reader.getBlendShapeTargetVertexIndices(dnaMeshIdx, bt);
                const auto dx = reader.getBlendShapeTargetDeltaXs(dnaMeshIdx, bt);
                const auto dy = reader.getBlendShapeTargetDeltaYs(dnaMeshIdx, bt);
                const auto dz = reader.getBlendShapeTargetDeltaZs(dnaMeshIdx, bt);
                const std::uint32_t numStatedIndices = static_cast<std::uint32_t>(vi.size());
                // The import gate refused component lists shorter than the
                // index list; the entries past it are no delta's.
                const std::size_t numPastIndices = dx.size() + dy.size() + dz.size() - 3u * vi.size();
                numDroppedDeltaEntries += numPastIndices;
                if (numPastIndices != 0u)
                    ++numLongTargets;
                const std::uint32_t n = totalDeltas == numStatedDeltas
                                            ? numStatedIndices
                                            : static_cast<std::uint32_t>(std::count_if(vi.begin(), vi.end(), held));
                tOff[bt] = cursor;
                tLen[bt] = n;
                bool ascending = n == numStatedIndices;
                for (std::uint32_t k = 1; k < n && ascending; ++k)
                    ascending = vi[k - 1u] <= vi[k];
                // One delta per vertex index; the import gate bounded the
                // component arrays by this list. A block takes one fetch of
                // its pool's range, so its cost does not follow the
                // accessors' inlining; nothing before its last element
                // mutates the image structurally.
                assert(static_cast<n2io::LengthType>(cursor) + n <= vIdx.length() &&
                       static_cast<n2io::LengthType>(cursor) + n <= deltas.length() &&
                       "dnaGeometryToDNA3: a blend-shape target's block past its pools");
                const auto deltaAt = [&dx, &dy, &dz](std::uint32_t src) { return tdm::fvec3{dx[src], dy[src], dz[src]}; };
                std::uint32_t nextIndex = 0;
                std::uint32_t nextDelta = 0;
                if (ascending) {
                    std::generate_n(vIdx.begin() + cursor, n, [&]() { return vi[nextIndex++]; });
                    std::generate_n(deltas.begin() + cursor, n, [&]() { return deltaAt(nextDelta++); });
                } else {
                    order.clear();
                    for (std::uint32_t k = 0; k < numStatedIndices; ++k) {
                        if (held(vi[k]))
                            order.push_back((static_cast<std::uint64_t>(vi[k]) << 32) | k);
                    }
                    const bool sorted = std::is_sorted(order.begin(), order.end());
                    std::sort(order.begin(), order.end());
                    std::generate_n(vIdx.begin() + cursor, n, [&]() {
                        return vi[static_cast<std::uint32_t>(order[nextIndex++])];
                    });
                    std::generate_n(deltas.begin() + cursor, n, [&]() {
                        return deltaAt(static_cast<std::uint32_t>(order[nextDelta++]));
                    });
                    if (!sorted)
                        ++reorderedTargets;
                }
                cursor += n;
            }
            if (numTargetsPast != 0u) {
                tallyMesh(targetsPast, dnaMeshIdx, numTargetsPast, "of", numBts);
            }
            if (reorderedTargets != 0u) {
                char note[192];
                std::snprintf(note,
                              sizeof(note),
                              "mesh %u: the vertex indices of %u of %u blend-shape targets are out of order; sorted "
                              "ascending with their deltas, the stated order dropped",
                              dnaMeshIdx,
                              reorderedTargets,
                              numBts);
                addNote(report, Report::Code::BlendShapeTargetVerticesOutOfOrder, note);
            }
            if (numLongTargets != 0u) {
                char note[256];
                std::snprintf(note,
                              sizeof(note),
                              "mesh %u blend shape targets: malformed DNA - the delta components of %u of %u targets carry "
                              "more entries than their vertex indices; zipped to the vertex-index lists, %zu entries dropped",
                              dnaMeshIdx,
                              static_cast<unsigned>(numLongTargets),
                              static_cast<unsigned>(numBts),
                              numDroppedDeltaEntries);
                addNote(report, Report::Code::MeshComponentListsSizedApart, note);
            }
        }
    }
    if (!layoutsPast.empty()) {
        auto note = impl::makeString("", 0u, alloc);
        note.append("vertexLayouts: malformed DNA - layouts naming a position at or past their mesh's vertex count, of "
                    "its layouts: ");
        note.append(layoutsPast);
        note.append("; kept as stated - dna3algo::validate's MeshGeometryIndexRange");
        addNote(report, Report::Code::MeshVertexLayoutPositionsPastNumVertices, note);
    }
    if (!influencesPast.empty()) {
        auto note = impl::makeString("", 0u, alloc);
        note.append("skins: malformed DNA - influences whose joint index is missing or past the rig's joints, of the "
                    "mesh's influences: ");
        note.append(influencesPast);
        note.append("; each joint index dropped, its weight kept with no joint");
        addNote(report, Report::Code::MeshSkinInfluencesPastJoints, note);
    }
    reportInfluenceCapsRaised(report, "DNA", influenceCapsRaised, alloc);
    if (!targetsPast.empty()) {
        auto note = impl::makeString("", 0u, alloc);
        note.append("blend shape targets: malformed DNA - targets whose channel index is past the rig's blend shape "
                    "channels, of the mesh's targets: ");
        note.append(targetsPast);
        note.append("; each channel index dropped, its target kept with no channel");
        addNote(report, Report::Code::MeshBlendShapeTargetsPastChannels, note);
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

void dna3GeometryToDNA(const dna3::Fragment& fragment,
                       dna::GeometryWriter& writer,
                       std::uint16_t numLODs,
                       Report& report,
                       const pma::PolyAllocator<char>& alloc) {
    const std::uint32_t kTotalLods = numLODs + 1u;
    const ChunkLODs meshChunks{fragment, dna3::units::meshIdTable, alloc};

    // PID -> DNA mesh index: the slot of DNA's mesh list, a null one keeping
    // its index; the definition gated the list's length.
    const auto meshOrder = meshOrderOf(fragment, Format::DNA, alloc);
    const auto meshPidToGlobal = pidToFormatIdx(meshOrder, alloc);
    reportMeshesOutsideRecordedList(fragment, Format::DNA, formatLabel<Format::DNA>(), report, alloc);
    // A row of a mesh outside the list leaves with the mesh that entry names;
    // a row naming no mesh the fragment defines, null included, and a row
    // naming a mesh past the units the list numbers are reported here.
    const auto definedMeshes = objectSlots(fragment, dna3::objects::Mesh, alloc);
    const auto namesNoMesh = [&](n2io::PersistentId mesh) { return definedMeshes.find(mesh) == definedMeshes.end(); };
    const n2io::ObjectType meshesAndChannels[] = {dna3::objects::Mesh, dna3::objects::BlendShapeChannel};
    const auto unnumberedMeshesAndChannels = unnumberedObjects(fragment, Format::DNA, meshesAndChannels, alloc);
    const auto namesMeshPastList = [&](n2io::PersistentId mesh) { return unnumberedMeshesAndChannels.count(mesh) != 0u; };
    const auto jointPidToGlobal = pidToFormatIdx(jointOrderOf(fragment, Format::DNA, alloc), alloc);
    const auto heldJoints = objectChunks(fragment, dna3::objects::Joint, alloc);
    const ChunkLODs channelChunks{fragment, dna3::units::blendShapeChannelIdTable, alloc};
    const auto channelPidToGlobal = buildPidToGlobalMap(
        numLODs,
        [&](std::uint32_t L) { return fragment.blendShapeChannels(channelChunks.ownerChunkOf(L)); },
        alloc);

    // Per-mesh blend-shape-target counter: DNA's btIdx is per-mesh local and
    // a std::uint16_t of the legacy format, which the read narrows to.
    auto perMeshBtCounter = impl::makeHashed<impl::KeyIndexMap>(alloc);
    // A blend-shape target entry's targets whose channel the export holds:
    // the target's position in the entry and its channel's DNA index.
    struct MappedTarget {
        std::uint32_t target;
        std::uint16_t channel;
    };
    auto mappedTargets = impl::makeVec<MappedTarget>(alloc);
    // The geometry and skin rows naming each DNA mesh index, over every slot
    // of the list meshPidToGlobal numbers, a null one included.
    pma::Vector<std::uint32_t> geometryRows(meshOrder.size(), 0u, alloc);
    pma::Vector<std::uint32_t> skinRows(meshOrder.size(), 0u, alloc);

    // Legacy DNA holds one UV channel: a mesh's set named "uv0" (the one the
    // legacy formats imply) is written, else its first listed set; every
    // other set is dropped by name.
    const auto uvSetIds = fragment.uvSets().ids();
    const auto uvSetNames = fragment.uvSets().names();
    auto uvSetSlot = impl::makeHashed<impl::PidIndexMap>(alloc);
    for (std::uint32_t s = 0; s < uvSetIds.length() && s < uvSetNames.length(); ++s)
        uvSetSlot.emplace(uvSetIds[s], s);
    // A set id that names no UVSet (null, or dangling) is described as such,
    // never as a set with an empty name; the validator owns that verdict.
    const auto uvSetNameOf = [&](n2io::Buffer<const n2io::PersistentId> ids, std::uint32_t s, n2io::Buffer<const char>& name) {
        if (s >= ids.length())
            return false;
        const auto it = uvSetSlot.find(ids[s]);
        if (it == uvSetSlot.end())
            return false;
        name = uvSetNames[it->second];
        return true;
    };
    const auto describeSet = [&](n2io::Buffer<const n2io::PersistentId> ids, std::uint32_t s, char* out, std::size_t size) {
        n2io::Buffer<const char> nm;
        if (uvSetNameOf(ids, s, nm)) {
            std::snprintf(out,
                          size,
                          "UV set \"%.*s\"",
                          impl::printedLength<128>(nm.length()),
                          nm.data() != nullptr ? nm.data() : "");
        } else {
            std::snprintf(out, size, "a UV set id naming no UVSet");
        }
    };
    const auto isUv0 = [&](n2io::Buffer<const n2io::PersistentId> ids, std::uint32_t s) {
        n2io::Buffer<const char> nm;
        return uvSetNameOf(ids, s, nm) && isRestoredUVSetName(nm);
    };
    // A compressed-sparse lookup's columns and its pools are independently
    // sized and UnitLayout ties none of them together; a malformed fragment
    // can size them apart. Every lookup below - faces, skin influences,
    // blend-shape targets - is walked over its columns' common prefix, each
    // span exported as far as its pools hold it, and the rest REPORTED:
    // never one column walked by another's length.

    for (std::uint32_t L = 0; L < kTotalLods; ++L) {
        const auto geomProxies = fragment.meshGeometries(meshChunks.ownChunkOf(L)).geometries();
        impl::DroppedIndices geometriesNamingNoMesh;
        impl::DroppedIndices geometriesUnnumbered;
        for (std::uint32_t i = 0; i < geomProxies.length(); ++i) {
            const auto vg = geomProxies[i];
            const auto meshPidIt = meshPidToGlobal.find(vg.meshId());
            if (meshPidIt == meshPidToGlobal.end()) {
                if (namesNoMesh(vg.meshId())) {
                    geometriesNamingNoMesh.add(i);
                } else if (namesMeshPastList(vg.meshId())) {
                    geometriesUnnumbered.add(i);
                }
                continue;
            }
            const std::uint16_t m = meshPidIt->second;
            ++geometryRows[m];

            const auto positionPool = vg.positions();
            const std::uint32_t posN = static_cast<std::uint32_t>(positionPool.length());
            if (posN > 0u) {
                pma::Vector<dna::Position> positions(posN, dna::Position{}, alloc);
                for (std::uint32_t k = 0; k < posN; ++k) {
                    const tdm::fvec3 p = positionPool[k];
                    positions[k] = {p.values[0], p.values[1], p.values[2]};
                }
                writer.setVertexPositions(m, positions.data(), posN);
            }

            const auto normalPool = vg.normals();
            const std::uint32_t nrmN = static_cast<std::uint32_t>(normalPool.length());
            if (nrmN > 0u) {
                pma::Vector<dna::Normal> normals(nrmN, dna::Normal{}, alloc);
                for (std::uint32_t k = 0; k < nrmN; ++k) {
                    const tdm::fvec3 nrm = normalPool[k];
                    normals[k] = {nrm.values[0], nrm.values[1], nrm.values[2]};
                }
                writer.setVertexNormals(m, normals.data(), nrmN);
            }

            const auto uvSets = vg.uvs();
            const auto meshUVSetIds = vg.uvSetIds();
            const std::uint32_t uvSetN = static_cast<std::uint32_t>(uvSets.length());
            const std::uint32_t kept = writtenUVSetOf(uvSetN, [&](std::uint32_t s) { return isUv0(meshUVSetIds, s); });
            char keptSet[160];
            describeSet(meshUVSetIds, kept, keptSet, sizeof(keptSet));
            for (std::uint32_t s = 0; s < uvSetN; ++s) {
                if (s == kept)
                    continue;
                char droppedSet[160];
                describeSet(meshUVSetIds, s, droppedSet, sizeof(droppedSet));
                char note[400];
                std::snprintf(note,
                              sizeof(note),
                              "geometry/mesh %u: %s dropped, legacy DNA holds one UV channel (kept %s)",
                              m,
                              droppedSet,
                              keptSet);
                addNote(report, Report::Code::MeshUVSetsBeyondOne, note);
            }
            if (uvSetN != 0u) {
                const auto uvPool = uvSets[kept];
                const std::uint32_t uvN = static_cast<std::uint32_t>(uvPool.length());
                if (uvN > 0u) {
                    pma::Vector<dna::TextureCoordinate> uvs(uvN, dna::TextureCoordinate{}, alloc);
                    for (std::uint32_t k = 0; k < uvN; ++k) {
                        const tdm::fvec2 uv = uvPool[k];
                        uvs[k] = {uv.values[0], uv.values[1]};
                    }
                    writer.setVertexTextureCoordinates(m, uvs.data(), uvN);
                }
            }

            const auto layouts = vg.vertexLayouts();
            const std::uint32_t layoutN = static_cast<std::uint32_t>(layouts.length());
            if (layoutN > 0u) {
                pma::Vector<dna::VertexLayout> dnaLayouts(layoutN, dna::VertexLayout{}, alloc);
                for (std::uint32_t k = 0; k < layoutN; ++k) {
                    // DNA3's (pos, uv, normal) -> DNA's (pos, tex, normal).
                    const dna3::VertexLayout layout = layouts[k];
                    dnaLayouts[k] = {layout.positionIndex, layout.uvIndex, layout.normalIndex};
                }
                writer.setVertexLayouts(m, dnaLayouts.data(), layoutN);
            }

            const auto faceIndices = vg.faceVertexLayoutIndices();
            impl::forEachHeldFace(vg, m, report, [&](std::uint32_t f, std::uint32_t offset, std::uint32_t length) {
                pma::Vector<std::uint32_t> data(length, std::uint32_t{}, alloc);
                for (std::uint32_t k = 0; k < length; ++k) {
                    data[k] = faceIndices[static_cast<n2io::LengthType>(offset) + k];
                }
                writer.setFaceVertexLayoutIndices(m, f, data.data(), length);
            });
        }
        impl::reportUnresolvedMembers(report, "meshGeometries", L, "rows", geometriesNamingNoMesh, " with their geometry");
        impl::reportUnresolvedMembers(report,
                                      "meshGeometries",
                                      L,
                                      "rows",
                                      geometriesUnnumbered,
                                      " with their geometry",
                                      Report::Code::ReferencesNameNoExportedObject);

        {
            const auto meshes = fragment.meshes(meshChunks.ownChunkOf(L));
            const auto ids = meshes.ids();
            const auto mip = meshes.maxInfluencesPerVertex();
            for (std::uint32_t slot = 0; slot < ids.length(); ++slot) {
                const auto it = meshPidToGlobal.find(ids[slot]);
                if (it == meshPidToGlobal.end())
                    continue;
                if (slot < mip.length())
                    writer.setMaximumInfluencePerVertex(it->second, static_cast<std::uint16_t>(mip[slot]));
            }
        }

        const auto skinProxies = fragment.meshSkins(meshChunks.ownChunkOf(L)).skins();
        impl::DroppedIndices skinsNamingNoMesh;
        impl::DroppedIndices skinsUnnumbered;
        for (std::uint32_t i = 0; i < skinProxies.length(); ++i) {
            const auto sk = skinProxies[i];
            const auto meshPidIt = meshPidToGlobal.find(sk.meshId());
            if (meshPidIt == meshPidToGlobal.end()) {
                if (namesNoMesh(sk.meshId())) {
                    skinsNamingNoMesh.add(i);
                } else if (namesMeshPastList(sk.meshId())) {
                    skinsUnnumbered.add(i);
                }
                continue;
            }
            const std::uint16_t m = meshPidIt->second;
            ++skinRows[m];

            const auto offsets = sk.influenceOffsets();
            const auto lengths = sk.influenceLengths();
            const auto skW = sk.weights();
            const auto skJ = sk.jointIds();
            const n2io::LengthType skinLookupLength = std::min(offsets.length(), lengths.length());
            if (skinLookupLength != offsets.length() || skinLookupLength != lengths.length()) {
                char note[256];
                std::snprintf(note,
                              sizeof(note),
                              "geometry/mesh %u: malformed fragment - skin lookup columns sized apart (influenceOffsets %llu, "
                              "influenceLengths %llu); exporting the common prefix",
                              m,
                              static_cast<unsigned long long>(offsets.length()),
                              static_cast<unsigned long long>(lengths.length()));
                addNote(report, Report::Code::ParallelColumnsSizedApart, note);
            }
            const n2io::LengthType skinPoolLength = std::min(skW.length(), skJ.length());
            // The vertices whose span the pools do not hold whole, and the
            // lowest of them.
            std::uint32_t verticesPast = 0;
            std::uint32_t firstVertexPast = 0;
            // The vertices of the influences naming no joint DNA enumerates,
            // one per influence: a joint the rig holds or none.
            impl::DroppedIndices unnumbered;
            impl::DroppedIndices unresolved;
            const std::uint32_t numVertices = static_cast<std::uint32_t>(skinLookupLength);
            for (std::uint32_t v = numVertices; v-- > 0u;) {
                const std::uint32_t off = offsets[v];
                const std::uint32_t n = heldLength(off, lengths[v], skinPoolLength);
                if (n != lengths[v]) {
                    ++verticesPast;
                    firstVertexPast = v;
                }
                pma::Vector<float> vals(n, float{}, alloc);
                pma::Vector<std::uint16_t> joints(n, std::uint16_t{}, alloc);
                std::uint16_t kept = 0;
                for (std::uint32_t k = 0; k < n; ++k) {
                    const n2io::PersistentId joint = skJ[static_cast<n2io::LengthType>(off) + k];
                    const auto jIt = jointPidToGlobal.find(joint);
                    if (jIt == jointPidToGlobal.end()) {
                        (heldJoints.find(joint) != heldJoints.end() ? unnumbered : unresolved).add(v);
                        continue;
                    }
                    vals[kept] = skW[static_cast<n2io::LengthType>(off) + k];
                    joints[kept] = jIt->second;
                    ++kept;
                }
                writer.setSkinWeightsValues(m, v, vals.data(), kept);
                writer.setSkinWeightsJointIndices(m, v, joints.data(), kept);
            }
            if (verticesPast != 0u) {
                char note[320];
                std::snprintf(note,
                              sizeof(note),
                              "geometry/mesh %u: malformed fragment - %u vertex skin span(s) past the weights (%llu) / jointIds "
                              "(%llu) pools, the first vertex %u at [%u, %llu); exporting each one's prefix inside both pools",
                              m,
                              verticesPast,
                              static_cast<unsigned long long>(skW.length()),
                              static_cast<unsigned long long>(skJ.length()),
                              firstVertexPast,
                              offsets[firstVertexPast],
                              static_cast<unsigned long long>(offsets[firstVertexPast]) + lengths[firstVertexPast]);
                addNote(report, Report::Code::LookupSpansPastPool, note);
            }
            impl::reportUnresolvedMembers(report,
                                          "geometry/mesh",
                                          m,
                                          "skin influences on vertices",
                                          unresolved,
                                          " with their weights");
            impl::reportUnresolvedMembers(report,
                                          "geometry/mesh",
                                          m,
                                          "skin influences on vertices",
                                          unnumbered,
                                          " with their weights",
                                          Report::Code::ReferencesNameNoExportedObject);
        }
        impl::reportUnresolvedMembers(report, "meshSkins", L, "rows", skinsNamingNoMesh, " with their influences");
        impl::reportUnresolvedMembers(report,
                                      "meshSkins",
                                      L,
                                      "rows",
                                      skinsUnnumbered,
                                      " with their influences",
                                      Report::Code::ReferencesNameNoExportedObject);

        const auto bsProxies = fragment.blendShapeTargets(meshChunks.ownChunkOf(L)).targets();
        impl::DroppedIndices targetsNamingNoMesh;
        impl::DroppedIndices targetsUnnumbered;
        for (std::uint32_t i = 0; i < bsProxies.length(); ++i) {
            const auto row = bsProxies[i];
            const auto meshPidIt = meshPidToGlobal.find(row.meshId());
            if (meshPidIt == meshPidToGlobal.end()) {
                if (namesNoMesh(row.meshId())) {
                    targetsNamingNoMesh.add(i);
                } else if (namesMeshPastList(row.meshId())) {
                    targetsUnnumbered.add(i);
                }
                continue;
            }
            const std::uint16_t m = meshPidIt->second;

            // One row holds all of this mesh's targets in flat pools; unpack
            // each via its (blendShapeChannelId, offset, length) into a per-target DNA
            // write. bt is DNA's per-mesh target index (order preserved).
            const auto blendShapeChannelIds = row.blendShapeChannelIds();
            const auto tOff = row.targetOffsets();
            const auto tLen = row.targetLengths();
            const auto vi = row.vertexIndices();
            const auto deltaPool = row.deltas();
            const n2io::LengthType poolLength = std::min(vi.length(), deltaPool.length());
            const n2io::LengthType lookupLength = std::min(blendShapeChannelIds.length(), std::min(tOff.length(), tLen.length()));
            if (lookupLength != blendShapeChannelIds.length() || lookupLength != tOff.length() || lookupLength != tLen.length()) {
                char note[256];
                std::snprintf(note,
                              sizeof(note),
                              "geometry/mesh %u: malformed fragment - blend-shape target lookup columns sized apart "
                              "(blendShapeChannelIds %llu, targetOffsets %llu, targetLengths %llu); exporting the common prefix",
                              m,
                              static_cast<unsigned long long>(blendShapeChannelIds.length()),
                              static_cast<unsigned long long>(tOff.length()),
                              static_cast<unsigned long long>(tLen.length()));
                addNote(report, Report::Code::ParallelColumnsSizedApart, note);
            }
            const std::uint32_t numTargets = static_cast<std::uint32_t>(lookupLength);
            mappedTargets.clear();
            impl::DroppedIndices unresolved;
            impl::DroppedIndices channelsUnnumbered;
            for (std::uint32_t t = 0; t < numTargets; ++t) {
                const auto channelPidIt = channelPidToGlobal.find(blendShapeChannelIds[t]);
                if (channelPidIt != channelPidToGlobal.end()) {
                    mappedTargets.push_back(MappedTarget{t, channelPidIt->second});
                } else {
                    (unnumberedMeshesAndChannels.count(blendShapeChannelIds[t]) != 0u ? channelsUnnumbered : unresolved).add(t);
                }
            }
            impl::reportUnresolvedMembers(report, "geometry/mesh", m, "blend shape targets", unresolved, " with their deltas");
            impl::reportUnresolvedMembers(report,
                                          "geometry/mesh",
                                          m,
                                          "blend shape targets",
                                          channelsUnnumbered,
                                          " with their deltas",
                                          Report::Code::ReferencesNameNoExportedObject);
            if (mappedTargets.empty())
                continue;
            const std::uint64_t mesh = m;
            auto& nextTarget = perMeshBtCounter[mesh];
            impl::sizeLegacyTable<std::uint16_t>(
                static_cast<std::size_t>(nextTarget) + mappedTargets.size(),
                [&](std::uint16_t last) { writer.setBlendShapeTargetVertexIndices(m, last, nullptr, 0u); });
            for (const MappedTarget& target : mappedTargets) {
                const std::uint32_t t = target.target;
                const std::uint16_t channelGlobal = target.channel;
                const std::uint16_t bt = static_cast<std::uint16_t>(nextTarget++);
                writer.setBlendShapeChannelIndex(m, bt, channelGlobal);

                const std::uint32_t off = tOff[t];
                const std::uint32_t n = heldLength(off, tLen[t], poolLength);
                if (n != tLen[t]) {
                    char note[256];
                    std::snprintf(note,
                                  sizeof(note),
                                  "geometry/mesh %u blend-shape target %u: malformed fragment - spans [%u, %llu) past the "
                                  "vertexIndices (%llu) / deltas (%llu) pools; exporting the common prefix",
                                  m,
                                  bt,
                                  off,
                                  static_cast<unsigned long long>(off) + tLen[t],
                                  static_cast<unsigned long long>(vi.length()),
                                  static_cast<unsigned long long>(deltaPool.length()));
                    addNote(report, Report::Code::LookupSpansPastPool, note);
                }
                if (n == 0u)
                    continue;
                pma::Vector<std::uint32_t> vIdx(n, std::uint32_t{}, alloc);
                for (std::uint32_t k = 0; k < n; ++k)
                    vIdx[k] = vi[static_cast<n2io::LengthType>(off) + k];
                writer.setBlendShapeTargetVertexIndices(m, bt, vIdx.data(), n);
                pma::Vector<dna::Delta> deltas(n, dna::Delta{}, alloc);
                for (std::uint32_t k = 0; k < n; ++k) {
                    const tdm::fvec3 d = deltaPool[static_cast<n2io::LengthType>(off) + k];
                    deltas[k] = {d.values[0], d.values[1], d.values[2]};
                }
                writer.setBlendShapeTargetDeltas(m, bt, deltas.data(), n);
            }
        }
        impl::reportUnresolvedMembers(report, "blendShapeTargets", L, "rows", targetsNamingNoMesh, " with their targets");
        impl::reportUnresolvedMembers(report,
                                      "blendShapeTargets",
                                      L,
                                      "rows",
                                      targetsUnnumbered,
                                      " with their targets",
                                      Report::Code::ReferencesNameNoExportedObject);
    }
    const auto reportRowsRepeated = [&](const char* table, const pma::Vector<std::uint32_t>& rows, const char* replaced) {
        auto tally = impl::makeString("", 0u, alloc);
        for (std::size_t m = 0; m < rows.size(); ++m) {
            if (rows[m] < 2u)
                continue;
            char entry[48];
            std::snprintf(entry,
                          sizeof(entry),
                          "%smesh %u %u rows",
                          tally.empty() ? "" : ", ",
                          static_cast<unsigned>(m),
                          static_cast<unsigned>(rows[m]));
            tally.append(entry);
        }
        if (tally.empty())
            return;
        auto note = impl::makeString(table, std::strlen(table), alloc);
        note.append(": meshes several rows name, legacy DNA holding one: ");
        note.append(tally);
        note.append("; each row written over the ones before it in unit and row order, ");
        note.append(replaced);
        addNote(report, Report::Code::MeshNamedBySeveralRows, note);
    };
    reportRowsRepeated("meshGeometries",
                       geometryRows,
                       "a non-empty pool replacing the one before and a face the one of its index");
    reportRowsRepeated("meshSkins", skinRows, "a vertex's influences replacing the ones of its index");
}

bool findMetadataValue(const dna3::Descriptor<dna3::ReadOnly>& desc, const char* key, impl::String& out) {
    const auto keys = desc.metadataKeys();
    const auto values = desc.metadataValues();
    const auto n = keys.length() < values.length() ? keys.length() : values.length();
    const std::size_t keyLen = std::strlen(key);
    for (std::uint32_t i = 0; i < n; ++i) {
        const auto k = keys[i];
        if (k.length() == keyLen && std::memcmp(k.data(), key, keyLen) == 0) {
            const auto v = values[i];
            N2IO_IGNORE_USELESS_CAST_PUSH
            out.assign(v.data(), static_cast<std::size_t>(v.length()));
            N2IO_IGNORE_USELESS_CAST_POP
            return true;
        }
    }
    return false;
}

void dna3DescriptorToDNA(const dna3::Fragment& fragment,
                         dna::DescriptorWriter& writer,
                         std::uint16_t finestLOD,
                         DNALayersWritten& written,
                         const pma::PolyAllocator<char>& alloc) {
    const auto desc = fragment.descriptor();

    auto kvStr = impl::makeString(alloc);
    auto kvBytes = impl::makeVec<char>(alloc);
    {
        const auto dbName = desc.databaseName();
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto dbNameStr = impl::makeString(dbName.data(), static_cast<std::size_t>(dbName.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        writer.setDBName(dbNameStr.c_str());
    }
    // An RDF-first merged fragment carries the DNA's rig name, which RDF
    // does not state, as a dna.name KV; prefer the overlay.
    if (findMetadataValue(desc, "dna.name", kvStr)) {
        writer.setName(kvStr.c_str());
    } else {
        const auto rigName = desc.assetName();
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto rigNameStr = impl::makeString(rigName.data(), static_cast<std::size_t>(rigName.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        writer.setName(rigNameStr.c_str());
    }
    // Conventions come from the schema Descriptor fields ALONE - they
    // describe the data as stored (the coordinate-system converter rewrites
    // both together), so no overlay may override them.
    const tdm::rot_sign kPositiveSigns{tdm::rot_dir::positive, tdm::rot_dir::positive, tdm::rot_dir::positive};
    const auto signs = desc.rotationSigns();
    const auto winding = faceWindingFromDNA3(desc.faceWindingOrder());
    writer.setTranslationUnit(translationMeasureFromDNA3(desc.translationMeasure()));
    writer.setRotationUnit(rotationMeasureFromDNA3(desc.rotationMeasure()));
    writer.setCoordinateSystem(desc.coordinateSystem());
    writer.setRotationSequence(desc.rotationSequence());
    writer.setRotationSign(signs);
    writer.setFaceWindingOrder(winding);
    if (desc.rotationSequence() != tdm::rot_seq::xyz || !(signs == kPositiveSigns) || winding == dna::FaceWindingOrder::cw) {
        written.descriptorExt = true;
    }

    // Extract DNA-specific scalars from the metadata KV soup, then pass
    // through every other key/value pair verbatim.
    auto val = impl::makeString(alloc);
    if (findMetadataValue(desc, "dna.archetype", val)) {
        writer.setArchetype(archetypeFromString(val.data(), val.size()));
    }
    if (findMetadataValue(desc, "dna.gender", val)) {
        writer.setGender(genderFromString(val.data(), val.size()));
    }
    if (findMetadataValue(desc, "dna.age", val)) {
        writer.setAge(static_cast<std::uint16_t>(std::atoi(val.c_str())));
    }
    writer.setLODCount(static_cast<std::uint16_t>(resolveNumLODs(fragment) - finestLOD));
    // DBMaxLOD is the database LOD of the stream's LOD 0; a fragment DNA
    // did not author counts from 0.
    FormatSource source{0u, 0u, 0u, impl::makeString("", 0u, alloc)};
    const bool authored = readFormatSource(fragment, Format::DNA, source);
    writer.setDBMaxLOD(static_cast<std::uint16_t>(source.databaseMaxLOD + finestLOD));
    if (authored) {
        writer.setDBComplexity(source.databaseComplexity.c_str());
    }
    const auto keys = desc.metadataKeys();
    const auto values = desc.metadataValues();
    const auto n = keys.length() < values.length() ? keys.length() : values.length();
    for (std::uint32_t i = 0; i < n; ++i) {
        const auto k = keys[i];
        // The dna.* keys are folded into the dedicated scalar setters: not
        // user metadata.
        if (k.length() >= 4 && std::memcmp(k.data(), "dna.", 4) == 0) {
            continue;
        }
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto keyStr = impl::makeString(k.data(), static_cast<std::size_t>(k.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        const auto v = values[i];
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto valStr = impl::makeString(v.data(), static_cast<std::size_t>(v.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        writer.setMetaData(keyStr.c_str(), valStr.c_str());
    }
}

namespace {

// One kind of object `format` lists per LOD, as the fragment holds
// it, for the references naming one; the format's index and listing of
// each object are read on first use.
class ListedObjects {
public:
    using Object = n2io::PersistentId;

    // `enumerated` is the kind as the importing file enumerates it, the
    // stored object of each index, for a kind whose references are read off
    // the file by its own indices and whose order no format order records;
    // null reads `format`'s enumeration (formatListOrder).
    ListedObjects(const dna3::Fragment& fragment,
                  Format format,
                  n2io::ObjectType type,
                  n2io::UnitType table,
                  const PidVec* enumerated,
                  std::uint16_t numLODs,
                  const pma::PolyAllocator<char>& alloc) :
        fragment_{&fragment},
        format_{format},
        type_{type},
        table_{table},
        enumerated_{enumerated},
        numLODs_{numLODs},
        alloc_{alloc},
        units_{objectChunks(fragment, type, alloc)},
        active_{pma::PolyAllocator<char>{alloc}},
        read_{false},
        order_{impl::makeVec<n2io::PersistentId>(alloc)},
        indices_{impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, std::uint16_t>>(alloc)},
        listings_{impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, pma::Vector<n2io::UnitId>>>(alloc)} {
        auto chunks = impl::makeVec<n2io::UnitId>(alloc);
        for (const auto& stored : units_) {
            chunks.push_back(stored.second);
        }
        std::sort(chunks.begin(), chunks.end());
        chunks.erase(std::unique(chunks.begin(), chunks.end()), chunks.end());
        active_.resize(chunks.empty() ? 0u : (static_cast<std::size_t>(chunks.back()) + 1u) * numLODs);
        for (const n2io::UnitId chunk : chunks) {
            visitActiveLODs(fragment, table, chunk, numLODs, [this, chunk, numLODs](n2io::UnitId lod) {
                active_[static_cast<std::size_t>(chunk) * numLODs + lod] = 1;
                return true;
            });
        }
    }

    // The format's index of `object` where a reference stored at `lod`, a
    // LOD of the axis, leaves it listed short: not active there
    // (dna3algo::activeAt) and not listed there by the format.
    // impl::kNoIndex for an object active there, one of another kind, one
    // the format does not enumerate and one the format lists at `lod` that
    // another import placed short of it.
    std::uint32_t shortAt(n2io::PersistentId object, std::uint32_t lod) {
        const auto stored = units_.find(object);
        if (stored == units_.end() || active_[static_cast<std::size_t>(stored->second) * numLODs_ + lod] != 0) {
            return impl::kNoIndex;
        }
        read();
        const auto index = indices_.find(object);
        if (index == indices_.end()) {
            return impl::kNoIndex;
        }
        const auto listing = listingOf(index->second);
        return std::binary_search(listing.begin(), listing.end(), lod) ? impl::kNoIndex : index->second;
    }

    // The object the format enumerates at `index`, the null id where it
    // enumerates none.
    n2io::PersistentId objectAt(std::size_t index) {
        read();
        return index < order_.size() ? order_[index] : n2io::PersistentId{};
    }

    // The LODs the format lists the object of `index` at, an index
    // shortAt gave: its listing where that is not the set its placement's
    // chunk states, else the LODs it is active at.
    pma::Vector<n2io::UnitId> listingOf(std::uint32_t index) const {
        const n2io::PersistentId object = order_[index];
        const auto listing = listings_.find(object);
        if (listing != listings_.end()) {
            return listing->second;
        }
        const auto stored = units_.find(object);
        return stored != units_.end() ? activityOf(*fragment_, table_, stored->second, numLODs_, alloc_)
                                      : impl::makeVec<n2io::UnitId>(alloc_);
    }

private:
    void read() {
        if (read_) {
            return;
        }
        if (enumerated_ != nullptr) {
            order_ = *enumerated_;
        } else {
            order_ = formatListOrder(*fragment_, format_, type_, alloc_);
        }
        indices_ = pidToFormatIdx(order_, alloc_);
        listings_ = readFormatLODSets(*fragment_, format_, alloc_);
        read_ = true;
    }

    const dna3::Fragment* fragment_;
    Format format_;
    n2io::ObjectType type_;
    n2io::UnitType table_;
    const PidVec* enumerated_;
    std::uint16_t numLODs_;
    pma::PolyAllocator<char> alloc_;
    impl::PidIndexMap units_;
    // [chunk * numLODs + lod] up to the last chunk an object of the type is
    // stored in, each such chunk by the set it states.
    pma::Vector<char> active_;
    bool read_;
    PidVec order_;
    pma::UnorderedMap<n2io::PersistentId, std::uint16_t> indices_;
    pma::UnorderedMap<n2io::PersistentId, pma::Vector<n2io::UnitId>> listings_;
};

constexpr std::size_t kNumJointAttributes = 9u;

// Runs once placement has settled: the joint pass may still move a joint
// the rows name.
void reportListedShort(const dna::Reader& reader,
                       const dna3::Fragment& fragment,
                       Report& report,
                       const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numLODs = reader.getLODCount();
    const LODPrefixTables lodPrefixTables{reader};
    const char* const claim = "not active at their LOD";
    const char* const kept = "both kept as stated";
    const char* const judge = "dna3algo::validate's InactiveReferenceAtLOD";
    char naming[96];
    {
        ListedObjects
            maps{fragment, Format::DNA, dna3::objects::AnimatedMap, dna3::units::animatedMapIdTable, nullptr, numLODs, alloc};
        impl::ListedShort<ListedObjects> computed{&maps, alloc};
        std::size_t rows = 0;
        const ChunkLODs chunks{fragment, dna3::units::animatedMapMapping, alloc};
        for (std::uint32_t L = 0; L < numLODs; ++L) {
            if (chunks.ownerChunkOf(L) == ChunkLODs::kNoChunk) {
                continue;
            }
            const auto mappings = fragment.animatedMapMappings(chunks.ownerChunkOf(L)).mappings();
            for (n2io::LengthType r = 0; r < mappings.length(); ++r) {
                rows += computed.add(mappings[r].animatedMapId, L) ? 1u : 0u;
            }
        }
        std::snprintf(naming, sizeof(naming), "%zu row(s) of the LOD prefix table name ", rows);
        computed.reportTallied(report,
                               Report::Code::AnimatedMapRowsPastListing,
                               "animatedMaps: malformed DNA",
                               naming,
                               "map",
                               claim,
                               "its rows computed down to",
                               kept,
                               judge,
                               [&reader](std::uint16_t map) { return reader.getAnimatedMapName(map); });
    }
    {
        const PidVec enumerated = dnaBlendShapeChannelPids(reader, fragment, alloc);
        ListedObjects channels{fragment,
                               Format::DNA,
                               dna3::objects::BlendShapeChannel,
                               dna3::units::blendShapeChannelIdTable,
                               &enumerated,
                               numLODs,
                               alloc};
        const char* const lead = "blendShapeChannels: malformed DNA";
        const auto channelName = [&reader](std::uint16_t channel) { return reader.getBlendShapeChannelName(channel); };
        // A row of the LOD prefix table is the DNA's own: the image holds
        // its control in its channel's cell, driving the channel where the
        // channel is listed, whichever prefix lists the row.
        {
            const auto outs = reader.getBlendShapeChannelOutputIndices();
            const auto lods = lodPrefixTables.blendShapeChannels();
            const std::size_t listed = lods.size() != 0u ? std::min<std::size_t>(lods[0], outs.size()) : 0u;
            impl::ListedShort<ListedObjects> computed{&channels, alloc};
            std::size_t rows = 0;
            for (std::size_t r = 0; r < listed; ++r) {
                rows += computed.add(channels.objectAt(outs[r]), prefixLodOf(lods, r)) ? 1u : 0u;
            }
            std::snprintf(naming, sizeof(naming), "%zu row(s) of the LOD prefix table name ", rows);
            computed.reportTallied(report,
                                   Report::Code::BlendShapeChannelRowsPastListing,
                                   lead,
                                   naming,
                                   "channel",
                                   "not listed at their LOD",
                                   "its rows computed down to",
                                   "the rows are imported, each channel driven at the LODs it is listed at",
                                   nullptr,
                                   channelName);
        }
        impl::ListedShort<ListedObjects> carried{&channels, alloc};
        std::size_t mappings = 0;
        std::size_t targets = 0;
        const ChunkLODs meshChunks{fragment, dna3::units::meshIdTable, alloc};
        for (std::uint32_t L = 0; L < numLODs; ++L) {
            const auto carrying = fragment.meshBlendShapeChannelMappings(meshChunks.ownChunkOf(L)).mappings();
            for (n2io::LengthType r = 0; r < carrying.length(); ++r) {
                mappings += carried.add(carrying[r].blendShapeChannelId, L) ? 1u : 0u;
            }
            const auto meshes = fragment.blendShapeTargets(meshChunks.ownChunkOf(L)).targets();
            for (n2io::LengthType m = 0; m < meshes.length(); ++m) {
                const auto blendShapeChannelIds = meshes[m].blendShapeChannelIds();
                for (n2io::LengthType t = 0; t < blendShapeChannelIds.length(); ++t) {
                    targets += carried.add(blendShapeChannelIds[t], L) ? 1u : 0u;
                }
            }
        }
        std::snprintf(naming,
                      sizeof(naming),
                      "%zu mesh blend-shape channel mapping(s) and %zu blend-shape target(s) name ",
                      mappings,
                      targets);
        carried.reportTallied(report,
                              Report::Code::MeshBlendShapeChannelsPastListing,
                              lead,
                              naming,
                              "channel",
                              claim,
                              "a mesh carrying it listed at",
                              kept,
                              judge,
                              channelName);
    }
    {
        // The rows tallied are the DNA's own: the image holds a
        // Quaternion-flagged joint's Euler rows as four quaternion rows,
        // and on a merge the rows the fragment held. Each is tallied
        // at the lowest-detail LOD whose prefix holds it, on the stored
        // joint DNA's recorded order gives its joint index, the pairing
        // the pass authoring the rows used. The image holds every row the
        // DNA states, so one with no row short of a listing ends the tally.
        ListedObjects joints{fragment, Format::DNA, dna3::objects::Joint, dna3::units::jointIdTable, nullptr, numLODs, alloc};
        bool anyShort = false;
        const ChunkLODs chunks{fragment, dna3::units::deltaBlock, alloc};
        for (std::uint32_t L = 0; L < numLODs && !anyShort; ++L) {
            if (chunks.ownerChunkOf(L) == ChunkLODs::kNoChunk) {
                continue;
            }
            const auto blocks = fragment.deltaBlocks(chunks.ownerChunkOf(L)).blocks();
            for (n2io::LengthType b = 0; b < blocks.length() && !anyShort; ++b) {
                const auto jointIds = blocks[b].jointIds();
                for (n2io::LengthType r = 0; r < jointIds.length() && !anyShort; ++r) {
                    anyShort = joints.shortAt(jointIds[r], L) != impl::kNoIndex;
                }
            }
        }
        impl::ListedShort<ListedObjects> computed{&joints, alloc};
        std::size_t rows = 0;
        const std::uint16_t numGroups = anyShort ? reader.getJointGroupCount() : std::uint16_t{0};
        for (std::uint16_t g = 0; g < numGroups; ++g) {
            const auto lods = reader.getJointGroupLODs(g);
            const auto outputs = reader.getJointGroupOutputIndices(g);
            const std::size_t listed = lods.size() == 0u ? 0u : std::min<std::size_t>(lods[0], outputs.size());
            for (std::size_t r = 0; r < listed; ++r) {
                std::uint32_t lod = 0;
                for (std::uint32_t L = 1; L < numLODs && L < lods.size() && r < lods[L]; ++L) {
                    lod = L;
                }
                rows += computed.add(joints.objectAt(outputs[r] / kNumJointAttributes), lod) ? 1u : 0u;
            }
        }
        std::snprintf(naming, sizeof(naming), "%zu joint group row(s) name ", rows);
        computed.reportTallied(report,
                               Report::Code::JointGroupRowsPastListing,
                               "joints: malformed DNA",
                               naming,
                               "joint",
                               claim,
                               "its rows computed down to",
                               kept,
                               judge,
                               [&reader](std::uint16_t joint) { return reader.getJointName(joint); });
    }
}

bool neutralJointComponentsGate(const dna::DefinitionReader& reader) {
    const NeutralJointComponents unequal = unequalNeutralJointComponents(reader);
    if (unequal.transform != NeutralJointComponents::Transform::None) {
        std::fprintf(stderr,
                     "importDNABytes: the DNA states %zu x, %zu y and %zu z neutral joint %s components; the import "
                     "refuses\n",
                     unequal.xs,
                     unequal.ys,
                     unequal.zs,
                     unequal.transform == NeutralJointComponents::Transform::Translation ? "translation" : "rotation");
        return false;
    }
    return true;
}

bool dnaBytesToDNA3Fragment(av::ConstArrayView<char> dnaBytes,
                            dna3::Fragment& fragment,
                            Report& report,
                            const ImportConfig* config,
                            pma::MemoryResource* memRes) {
    const pma::PolyAllocator<char> alloc{memRes};
    if (!conversionGated(fragment, "importDNABytes", "import")) {
        return false;
    }
    if (!unitSpanGate("importDNABytes", "import", fragment)) {
        return false;
    }
    const auto formatExtension = attachFormatExtension(fragment, memRes);
    // A populated fragment (e.g. RDF imported first) is MERGED into: shared
    // anchors (joints, meshes, controls, animated maps, RBF/expression graph)
    // are reused; DNA layers only its own subsystems (blend-shape channels,
    // delta groups, joint behavior metadata, mesh geometry). Cross-references
    // resolve through the shared anchors' authoring order.
    const bool merge = fragment.unitIdSpan() != 0u;
    // Merge lookups are read-only; the const view avoids auto-creating units.
    const dna3::Fragment& cfrag = fragment;

    auto stream = pma::makeScoped<trio::MemoryStream>(memRes);
    stream->write(dnaBytes.data(), dnaBytes.size());
    stream->seek(0);
    auto reader = pma::makeScoped<dna::BinaryStreamReader>(stream.get(), dna::Configuration{}, memRes);
    reader->read();
    if (!sc::Status::isOk()) {
        std::fprintf(stderr, "importDNABytes: DNA read failed - %s\n", sc::Status::get().message);
        return false;
    }
    const char* unknownConvention = dnaDescriptorConventionUnknown(*reader);
    if (unknownConvention != nullptr) {
        std::fprintf(stderr, "importDNABytes: the DNA's %s names no known value; the import refuses\n", unknownConvention);
        return false;
    }
    if (!singleImportGate("importDNABytes", "DNA", cfrag, Format::DNA)) {
        return false;
    }
    if (merge && !rewrittenSolverGate("importDNABytes", "DNA", cfrag, reader->getRBFSolverCount(), [&](std::uint16_t g) {
            return reader->getRBFSolverName(g);
        })) {
        return false;
    }

    const LODPrefixTables lodPrefixTables{*reader};
    // Cross-array gates over the three row-prefix behavior sections: the
    // behavior pass below indexes the parallel arrays BARE by the LOD prefix
    // table, this gate its single bound. The arrays are independently
    // serialized and the legacy reader leaves most of their lengths unjudged
    // - a malformed file drives OOB reads. Bound in the write direction (a
    // well-formed file always passes: lods[L] <= rows, and each parallel
    // column covers the declared rows); the one equality, the length of a
    // prefix table as read, is the structural invariant the legacy
    // evaluators read by.
    {
        const std::uint16_t numLODs = reader->getLODCount();
        const std::uint16_t numJgs = reader->getJointGroupCount();
        const auto prefixRows = [numLODs](const av::ConstArrayView<std::uint16_t>& lods) {
            std::uint16_t maxRows = 0;
            for (std::uint16_t L = 0; L < numLODs && L < lods.size(); ++L) {
                maxRows = std::max(maxRows, lods[L]);
            }
            return maxRows;
        };
        // The prefix tables must be NON-INCREASING (a lower LOD's rows are a
        // prefix of a higher LOD's - the writers construct them that way):
        // the behavior pass stores a row on the chunk of the lowest LOD
        // listing it, active at every LOD above, which a table listing a row
        // at LOD 2 and LOD 0 but not LOD 1 cannot express.
        const auto prefixNonIncreasing = [numLODs](const av::ConstArrayView<std::uint16_t>& lods) {
            for (std::uint16_t L = 1; L < numLODs && L < lods.size(); ++L) {
                if (lods[L] > lods[L - 1u]) {
                    return false;
                }
            }
            return true;
        };
        // A table malformed as read is refused before any per-LOD arithmetic
        // over it, a joint group's among them.
        for (std::uint16_t g = 0; g < numJgs; ++g) {
            const auto lods = reader->getJointGroupLODs(g);
            if (!lodPrefixTables.wellFormed(lods)) {
                std::fprintf(stderr,
                             "importDNABytes: malformed DNA - joint group %u LOD prefix table has %zu entries, "
                             "the rig declares %u LODs; refusing to convert\n",
                             g,
                             lods.size(),
                             numLODs);
                return false;
            }
        }
        for (const LODPrefixTables::Table& table : lodPrefixTables.tables()) {
            if (!lodPrefixTables.wellFormed(table.read)) {
                std::fprintf(stderr,
                             "importDNABytes: malformed DNA - %s LOD prefix table has %zu entries, "
                             "the rig declares %u LODs; refusing to convert\n",
                             table.section,
                             table.read.size(),
                             numLODs);
                return false;
            }
        }
        for (std::uint16_t g = 0; g < numJgs; ++g) {
            const auto lods = reader->getJointGroupLODs(g);
            const auto outs = reader->getJointGroupOutputIndices(g);
            const auto vals = reader->getJointGroupValues(g);
            const std::size_t cols = reader->getJointGroupInputIndices(g).size();
            std::uint16_t maxRows = 0;
            for (std::uint16_t L = 0; L < numLODs && L < lods.size(); ++L) {
                maxRows = std::max(maxRows, lods[L]);
            }
            if (!prefixNonIncreasing(lods) || maxRows > outs.size() || static_cast<std::size_t>(maxRows) * cols > vals.size()) {
                std::fprintf(stderr,
                             "importDNABytes: malformed DNA - joint group %u LOD prefix table is "
                             "non-monotonic or declares %u rows past the carried %zu output indices / %zu values over "
                             "%zu columns; refusing to convert\n",
                             g,
                             maxRows,
                             outs.size(),
                             vals.size(),
                             cols);
                return false;
            }
        }

        // A DNA's joint groups are judged among themselves alone, so they
        // join no delta group the fragment already holds: beside those a
        // component's rows could land in a second block.
        if (numJgs != 0u && cfrag.deltaGroups().ids().length() != 0u) {
            std::fprintf(stderr,
                         "importDNABytes: the DNA carries %u joint groups and the fragment already holds %u delta "
                         "groups; one joint's rows of one component are one delta block's, which joint groups imported "
                         "beside stored delta groups cannot be held to; refusing to convert\n",
                         static_cast<unsigned>(numJgs),
                         static_cast<unsigned>(cfrag.deltaGroups().ids().length()));
            return false;
        }

        // One joint's rows of one component - translation, rotation or
        // scale - are one delta block's: one joint group's, listed down to
        // one LOD, each output index once. A DNA listing them apart, or one
        // index twice in a group, is refused; a row no LOD lists is never
        // authored and is not judged.
        {
            constexpr std::uint16_t kUnlisted = 0xFFFFu;
            constexpr std::size_t kNumComponents = 3u;
            struct ComponentRows {
                std::uint16_t group;
                std::uint16_t lod;
            };
            const std::uint16_t numJoints = reader->getJointCount();
            pma::Vector<ComponentRows> firstRows(static_cast<std::size_t>(numJoints) * kNumComponents,
                                                 ComponentRows{kUnlisted, kUnlisted},
                                                 alloc);
            pma::Vector<std::uint16_t> listingGroup(static_cast<std::size_t>(numJoints) * kNumJointAttributes, kUnlisted, alloc);
            for (std::uint16_t g = 0; g < numJgs; ++g) {
                const auto lods = reader->getJointGroupLODs(g);
                const auto outs = reader->getJointGroupOutputIndices(g);
                const std::size_t rows = lods.size() == 0u ? 0u : lods[0];
                for (std::size_t r = 0; r < rows; ++r) {
                    const std::uint16_t joint = static_cast<std::uint16_t>(outs[r] / kNumJointAttributes);
                    if (joint >= numJoints) {
                        continue;
                    }
                    if (listingGroup[outs[r]] == g) {
                        const auto name = reader->getJointName(joint);
                        std::fprintf(stderr,
                                     "importDNABytes: joint group %u lists output index %u (joint %u, %.*s) "
                                     "twice; a joint group lists one output index once; refusing to convert\n",
                                     static_cast<unsigned>(g),
                                     static_cast<unsigned>(outs[r]),
                                     static_cast<unsigned>(joint),
                                     impl::printedLength<128>(name.size()),
                                     name.data());
                        return false;
                    }
                    listingGroup[outs[r]] = g;
                    std::uint16_t lod = 0;
                    for (std::uint16_t L = 1; L < numLODs && r < lods[L]; ++L) {
                        lod = L;
                    }
                    const std::size_t component = (outs[r] % kNumJointAttributes) / 3u;
                    ComponentRows& first = firstRows[static_cast<std::size_t>(joint) * kNumComponents + component];
                    if (first.group == kUnlisted) {
                        first = ComponentRows{g, lod};
                        continue;
                    }
                    if (first.group == g && first.lod == lod) {
                        continue;
                    }
                    static const char* const kComponentNames[] = {"translation", "rotation", "scale"};
                    const auto name = reader->getJointName(joint);
                    std::fprintf(stderr,
                                 "importDNABytes: joint %u (%.*s) has %s rows in joint group %u listed down to "
                                 "LOD %u and in joint group %u listed down to LOD %u; one joint's rows of one component "
                                 "are one joint group's, listed down to one LOD; refusing to convert\n",
                                 static_cast<unsigned>(joint),
                                 impl::printedLength<128>(name.size()),
                                 name.data(),
                                 kComponentNames[component],
                                 static_cast<unsigned>(first.group),
                                 static_cast<unsigned>(first.lod),
                                 static_cast<unsigned>(g),
                                 static_cast<unsigned>(lod));
                    return false;
                }
            }
        }

        {
            const auto lods = lodPrefixTables.blendShapeChannels();
            const std::uint16_t maxRows = prefixRows(lods);
            const auto ins = reader->getBlendShapeChannelInputIndices();
            const auto outs = reader->getBlendShapeChannelOutputIndices();
            if (!prefixNonIncreasing(lods) || maxRows > ins.size() || maxRows > outs.size()) {
                std::fprintf(stderr,
                             "importDNABytes: malformed DNA - blend-shape channel LOD prefix table is "
                             "non-monotonic or declares %u rows past the carried %zu input / %zu output indices; "
                             "refusing to convert\n",
                             maxRows,
                             ins.size(),
                             outs.size());
                return false;
            }
        }
        {
            const auto lods = lodPrefixTables.animatedMaps();
            const std::uint16_t maxRows = prefixRows(lods);
            const std::size_t spans[] = {reader->getAnimatedMapInputIndices().size(),
                                         reader->getAnimatedMapOutputIndices().size(),
                                         reader->getAnimatedMapFromValues().size(),
                                         reader->getAnimatedMapToValues().size(),
                                         reader->getAnimatedMapSlopeValues().size(),
                                         reader->getAnimatedMapCutValues().size()};
            const std::size_t shortest = *std::min_element(std::begin(spans), std::end(spans));
            if (!prefixNonIncreasing(lods) || maxRows > shortest) {
                std::fprintf(stderr,
                             "importDNABytes: malformed DNA - animated map LOD prefix table is "
                             "non-monotonic or declares %u rows past the shortest parallel column (%zu); "
                             "refusing to convert\n",
                             maxRows,
                             shortest);
                return false;
            }
        }
        {
            // The behavior pass lands legacy row i in the unit of the lowest
            // LOD whose prefix lists it, and a map's rows live in one unit
            // (AnimatedMapMappingUnit): a prefix cutting through a map's rows
            // is refused here, naming the map, before the first write. A row
            // naming no map of the table is the behavior pass's null output.
            const auto lods = lodPrefixTables.animatedMaps();
            const auto outs = reader->getAnimatedMapOutputIndices();
            const std::uint16_t numMaps = reader->getAnimatedMapCount();
            const std::uint16_t kUnplaced = 0xFFFFu;
            pma::Vector<std::uint16_t> unitOfMap{static_cast<std::size_t>(numMaps), kUnplaced, alloc};
            for (std::uint16_t L = 0; L < numLODs; ++L) {
                const std::uint16_t rowEnd = (L < lods.size()) ? lods[L] : std::uint16_t{0};
                const std::uint16_t rowStart = ((L + 1u) < numLODs && (L + 1u) < lods.size()) ? lods[L + 1u] : std::uint16_t{0};
                for (std::uint16_t i = rowStart; i < rowEnd; ++i) {
                    const std::uint16_t map = outs[i];
                    if (map >= numMaps) {
                        continue;
                    }
                    if (unitOfMap[map] == kUnplaced) {
                        unitOfMap[map] = L;
                        continue;
                    }
                    if (unitOfMap[map] == L) {
                        continue;
                    }
                    const auto name = reader->getAnimatedMapName(map);
                    std::fprintf(stderr,
                                 "importDNABytes: animated map %u \"%.*s\" has rows at LOD %u and LOD %u of "
                                 "the LOD prefix table - a map's rows live in one unit; refusing to convert\n",
                                 map,
                                 impl::printedLength<128>(name.size()),
                                 name.data(),
                                 unitOfMap[map],
                                 L);
                    return false;
                }
            }
        }
        {
            // The rows are one activation relation, a (control, map) pair's
            // band one row per [from, to] interval: the evaluator reads a run
            // of consecutive rows of one pair as one interval group (the first
            // interval holding the input fires, the rest of the run is
            // skipped) and the export writes each LOD's rows grouped per map,
            // so a pair stated twice over one interval (endpoints compared as
            // the evaluator compares them, the two zeros one) and a pair whose
            // rows a LOD's segment splits into two runs by rows of other maps
            // - runs the export would join into one group - are refused here,
            // naming the map, before the first write.
            const auto lods = lodPrefixTables.animatedMaps();
            const auto ins = reader->getAnimatedMapInputIndices();
            const auto outs = reader->getAnimatedMapOutputIndices();
            const auto froms = reader->getAnimatedMapFromValues();
            const auto tos = reader->getAnimatedMapToValues();
            const std::uint16_t rows = lods.size() != 0u ? lods[0] : std::uint16_t{0};
            struct RowKey {
                std::uint64_t pair;
                std::uint64_t interval;
                bool operator==(const RowKey& other) const {
                    return pair == other.pair && interval == other.interval;
                }
            };
            struct RowKeyHash {
                std::size_t operator()(const RowKey& k) const {
                    const std::uint64_t words[] = {k.pair, k.interval};
                    return impl::hashWords(words, 2u);
                }
            };
            const auto nameOf = [&reader](std::uint16_t map) {
                return map < reader->getAnimatedMapCount() ? reader->getAnimatedMapName(map) : av::StringView{};
            };
            auto seen = impl::makeHashed<impl::Map<RowKey, std::uint16_t, RowKeyHash>>(alloc);
            for (std::uint16_t i = 0; i < rows; ++i) {
                // The interval as the import stores it.
                dna3::AnimatedMapMapping band{};
                setBand(&band, froms[i], tos[i]);
                const RowKey key{(static_cast<std::uint64_t>(ins[i]) << 16) | outs[i],
                                 (static_cast<std::uint64_t>(impl::endpointBitsOf(band.fromValue)) << 32) |
                                     impl::endpointBitsOf(band.toValue)};
                if (seen.emplace(key, i).second) {
                    continue;
                }
                const auto name = nameOf(outs[i]);
                std::fprintf(stderr,
                             "importDNABytes: animated map %u \"%.*s\" has two rows for control %u over the "
                             "interval [%g, %g] - a pair's band holds one row per interval; refusing to convert\n",
                             outs[i],
                             impl::printedLength<128>(name.size()),
                             name.data() != nullptr ? name.data() : "",
                             ins[i],
                             static_cast<double>(froms[i]),
                             static_cast<double>(tos[i]));
                return false;
            }
            // Per LOD segment and per map: the map's latest row. Grouping the
            // segment's rows per map joins two rows of one pair exactly when
            // every row between them is another map's - the map's latest row
            // is then the pair's own, and not the row before.
            auto lastRowOfMap = impl::makeHashed<impl::KeyIndexMap>(alloc);
            for (std::uint16_t L = 0; L < numLODs && L < lods.size(); ++L) {
                const std::uint16_t end = lods[L];
                const std::uint16_t start = (L + 1u) < lods.size() ? lods[L + 1u] : std::uint16_t{0};
                lastRowOfMap.clear();
                for (std::uint16_t i = start; i < end; ++i) {
                    const auto last = lastRowOfMap.find(outs[i]);
                    const bool joined = last != lastRowOfMap.end() && ins[last->second] == ins[i] && last->second + 1u != i;
                    const std::uint64_t output = outs[i];
                    lastRowOfMap[output] = i;
                    if (!joined) {
                        continue;
                    }
                    const auto name = nameOf(outs[i]);
                    std::fprintf(stderr,
                                 "importDNABytes: animated map %u \"%.*s\" has rows for control %u in two runs "
                                 "of LOD %u's rows - the evaluator reads a run as one interval group and the export groups a "
                                 "map's rows together; refusing to convert\n",
                                 outs[i],
                                 impl::printedLength<128>(name.size()),
                                 name.data() != nullptr ? name.data() : "",
                                 ins[i],
                                 static_cast<unsigned>(L));
                    return false;
                }
            }
        }
        {
            // The PSD triplet is the same shape: three independently
            // serialized parallel arrays indexed together by the row loop.
            const std::size_t rows = reader->getPSDRowIndices().size();
            const std::size_t cols = reader->getPSDColumnIndices().size();
            const std::size_t vals = reader->getPSDValues().size();
            if (rows > cols || rows > vals) {
                std::fprintf(stderr,
                             "importDNABytes: malformed DNA - PSD carries %zu row indices but only %zu "
                             "column indices and %zu values; refusing to convert\n",
                             rows,
                             cols,
                             vals);
                return false;
            }
        }
        {
            // A twist / swing setup's blend weights pair with its outputs by position.
            for (std::uint16_t t = 0; t < reader->getTwistCount(); ++t) {
                const std::size_t outputs = reader->getTwistOutputJointIndices(t).size();
                const std::size_t weights = reader->getTwistBlendWeights(t).size();
                if (outputs != weights) {
                    std::fprintf(stderr,
                                 "importDNABytes: malformed DNA - twist setup %u lists %zu output joints but %zu "
                                 "blend weights; refusing to convert\n",
                                 t,
                                 outputs,
                                 weights);
                    return false;
                }
            }
            for (std::uint16_t s = 0; s < reader->getSwingCount(); ++s) {
                const std::size_t outputs = reader->getSwingOutputJointIndices(s).size();
                const std::size_t weights = reader->getSwingBlendWeights(s).size();
                if (outputs != weights) {
                    std::fprintf(stderr,
                                 "importDNABytes: malformed DNA - swing setup %u lists %zu output joints but %zu "
                                 "blend weights; refusing to convert\n",
                                 s,
                                 outputs,
                                 weights);
                    return false;
                }
            }
        }
        {
            // An RBF pose's output weights pair with its outputs by position.
            for (std::uint16_t p = 0; p < reader->getRBFPoseCount(); ++p) {
                const std::size_t outputs = reader->getRBFPoseOutputControlIndices(p).size();
                const std::size_t weights = reader->getRBFPoseOutputControlWeights(p).size();
                if (outputs != weights) {
                    std::fprintf(stderr,
                                 "importDNABytes: malformed DNA - RBF pose %u lists %zu output controls but %zu "
                                 "output weights; refusing to convert\n",
                                 p,
                                 outputs,
                                 weights);
                    return false;
                }
            }
        }
        {
            // Blend-shape target deltas are three component arrays parallel
            // to the target's vertex-index list, zipped by that list in the
            // geometry pass.
            const std::uint16_t numMeshes = reader->getMeshCount();
            for (std::uint16_t m = 0; m < numMeshes; ++m) {
                const std::uint16_t numTargets = reader->getBlendShapeTargetCount(m);
                for (std::uint16_t bt = 0; bt < numTargets; ++bt) {
                    const std::size_t rows = reader->getBlendShapeTargetVertexIndices(m, bt).size();
                    if (rows > reader->getBlendShapeTargetDeltaXs(m, bt).size() ||
                        rows > reader->getBlendShapeTargetDeltaYs(m, bt).size() ||
                        rows > reader->getBlendShapeTargetDeltaZs(m, bt).size()) {
                        std::fprintf(stderr,
                                     "importDNABytes: malformed DNA - mesh %u blend-shape target %u lists %zu "
                                     "vertex indices but carries fewer deltas; refusing to convert\n",
                                     m,
                                     bt,
                                     rows);
                        return false;
                    }
                }
            }
        }
        {
            // A vertex layout is one entry of each of three index lists,
            // zipped by the position list in the geometry pass.
            const std::uint16_t numMeshes = reader->getMeshCount();
            for (std::uint16_t m = 0; m < numMeshes; ++m) {
                const std::size_t layouts = reader->getVertexLayoutPositionIndices(m).size();
                const std::size_t textureCoordinates = reader->getVertexLayoutTextureCoordinateIndices(m).size();
                const std::size_t normals = reader->getVertexLayoutNormalIndices(m).size();
                if (layouts > textureCoordinates || layouts > normals) {
                    std::fprintf(stderr,
                                 "importDNABytes: malformed DNA - mesh %u lists %zu vertex layout position "
                                 "indices but %zu texture coordinate and %zu normal indices; refusing to convert\n",
                                 m,
                                 layouts,
                                 textureCoordinates,
                                 normals);
                    return false;
                }
            }
        }
    }

    if (merge) {
        // The fragment's data is expressed in the descriptor's conventions
        // and merge copies values verbatim, so a source in different
        // conventions cannot merge losslessly - convert it first. Unset
        // descriptor values (Invalid enums, zeroed signs) don't gate and are
        // adopted from the source; the sequence default is a convention and
        // does.
        const auto desc = cfrag.descriptor();
        const auto signs = desc.rotationSigns();
        const bool signsSet = rotationSignsAuthored(signs);
        const char* mismatch = nullptr;
        const char* advice = "convert one side first";
        if (desc.translationMeasure() != dna3::TranslationMeasure::Invalid &&
            desc.translationMeasure() != translationMeasureToDNA3(reader->getTranslationUnit())) {
            mismatch = "translationMeasure";
        } else if (desc.rotationMeasure() != dna3::RotationMeasure::Invalid &&
                   desc.rotationMeasure() != rotationMeasureToDNA3(reader->getRotationUnit())) {
            mismatch = "rotationMeasure";
        } else if (desc.coordinateSystem().valid<float>() && !(desc.coordinateSystem() == reader->getCoordinateSystem())) {
            mismatch = "coordinateSystem";
        } else if (desc.rotationSequence() != reader->getRotationSequence()) {
            mismatch = "rotationSequence";
        } else if (signsSet && !(signs == reader->getRotationSign())) {
            mismatch = "rotationSigns";
        } else if (desc.faceWindingOrder() != dna3::FaceWinding::Invalid &&
                   desc.faceWindingOrder() != faceWindingToDNA3(reader->getFaceWindingOrder())) {
            mismatch = "faceWindingOrder";
        } else if (!sameText(desc.databaseName(), reader->getDBName())) {
            // The database name is the rig's identity, the empty name included.
            mismatch = "databaseName";
            advice = "the files name two databases";
        }
        if (mismatch != nullptr) {
            std::fprintf(stderr,
                         "importDNABytes: merge aborted - the DNA's %s disagrees with the "
                         "already-imported rig's descriptor; %s\n",
                         mismatch,
                         advice);
            return false;
        }

        // The rig the fragment holds must describe the same number of LODs,
        // joints and GUI controls this DNA carries; a disagreeing number is a
        // data error, not a mergeable difference. A differing number of LODs
        // would leave the first importer's chunks past the second's LODs
        // unpaired.
        const std::uint32_t stampedLods = cfrag.descriptor().numLODs();
        if (stampedLods != static_cast<std::uint32_t>(reader->getLODCount())) {
            std::fprintf(stderr,
                         "importDNABytes: merge aborted - DNA carries %u LODs but the already-imported "
                         "rig declares %u%s; the pair is not a lossless match\n",
                         reader->getLODCount(),
                         stampedLods,
                         stampedLods == 0u ? " (descriptor never stamped - a merge cannot pair chunks without it)" : "");
            return false;
        }
        // Counted as DNA's lists number them: an object past the LOD axis is
        // no DNA anchor and the merge leaves it as it is.
        const auto existingJoints =
            static_cast<std::uint32_t>(numberedPids(cfrag, Format::DNA, dna3::objects::Joint, alloc).size());
        const auto existingGui =
            static_cast<std::uint32_t>(numberedPids(cfrag, Format::DNA, dna3::objects::GUIControl, alloc).size());
        if (existingJoints != reader->getJointCount() || existingGui != reader->getGUIControlCount()) {
            std::fprintf(stderr,
                         "importDNABytes: merge aborted - DNA and the already-imported rig disagree on "
                         "shared anchors (joints %u vs %u, guiControls %u vs %u); the pair is not a lossless match\n",
                         reader->getJointCount(),
                         existingJoints,
                         reader->getGUIControlCount(),
                         existingGui);
            return false;
        }
    }

    if (!definitionGate("importDNABytes", reader->getLODCount(), reader->getJointCount(), [&](std::uint16_t g) {
            return reader->getJointParentIndex(g);
        })) {
        return false;
    }
    if (!neutralJointComponentsGate(*reader)) {
        return false;
    }
    if (!numControlsGate(*reader)) {
        return false;
    }
    if (!mlOperationIndexWidthGate(*reader)) {
        return false;
    }
    if (!meshListingGate(
            "importDNABytes",
            "DNA",
            "refusing to convert",
            reader->getLODCount(),
            reader->getMeshCount(),
            [&](std::uint16_t lod) { return reader->getMeshIndicesForLOD(lod); },
            [&](std::uint16_t mesh) { return reader->getMeshName(mesh); },
            alloc)) {
        return false;
    }
    if (merge && !jointParentsGate<Format::DNA>(
                     "importDNABytes",
                     cfrag,
                     reader->getJointCount(),
                     [&](std::uint16_t g) { return reader->getJointName(g); },
                     [&](std::uint16_t g) { return reader->getJointParentIndex(g); },
                     alloc)) {
        return false;
    }
    if (merge && !twistSwingPairingGate("importDNABytes",
                                        "DNA",
                                        cfrag,
                                        Format::DNA,
                                        reader->getTwistCount(),
                                        reader->getSwingCount(),
                                        alloc)) {
        return false;
    }
    // RBF: full author when no importer assigned poses/solvers yet, else layer
    // DNA's exclusive columns (pose scales/weights, solver hyperparameters,
    // driver values) onto the paired rows. The pairing and the channels are
    // gated here, before any write, so a refusal leaves the fragment
    // untouched.
    const n2io::UnitId unitIdSpan = unitIdSpanOf(fragment, reader->getLODCount());
    const bool rbfAuthored = countAcrossLods([&](std::uint32_t L) { return cfrag.rbfPoses(L); }, unitIdSpan) != 0u ||
                             countAcrossLods([&](std::uint32_t L) { return cfrag.rbfSolvers(L); }, unitIdSpan) != 0u;
    // A refusal withdraws what this import appended, with the writes it
    // undoes once there are any.
    const std::size_t recorded = report.length();
    const auto withdraw = [&report, recorded]() {
        ReportAccess::withdrawFrom(report, recorded);
        return false;
    };
    StoredRBFObjects rbf{impl::makeVec<n2io::PersistentId>(alloc), impl::makeVec<n2io::PersistentId>(alloc)};
    if (rbfAuthored && !rbfPairingGate<Format::DNA>(
                           "importDNABytes",
                           cfrag,
                           reader->getRBFPoseCount(),
                           [&](std::uint16_t pose) { return reader->getRBFPoseName(pose); },
                           reader->getRBFSolverCount(),
                           [&](std::uint16_t solver) { return reader->getRBFSolverName(solver); },
                           rbf,
                           report,
                           alloc)) {
        return false;
    }
    // Not in the length gate: the gates down to here withdraw nothing, and a refused import leaves no Repair entry.
    for (const LODPrefixTables::Table& table : lodPrefixTables.tables()) {
        if (table.readAbsent()) {
            char note[240];
            std::snprintf(note,
                          sizeof(note),
                          "%s: malformed DNA - the LOD prefix table holds %zu zero(s) where the rig declares %u LOD(s); it "
                          "lists no row, its section carries none, and it is read as absent",
                          table.family,
                          table.stated.size(),
                          static_cast<unsigned>(reader->getLODCount()));
            addNote(report, Report::Code::LODPrefixTableWithoutRowsSizedApartFromLODs, note);
        }
    }
    if (!rbfDriverCoverageGate(*reader, *reader, report, alloc)) {
        return withdraw();
    }
    const auto mlRoles = legacyMLControlRolesOf(*reader, alloc);
    if (!mlLodTablesWidthGate(*reader, mlRoles)) {
        return withdraw();
    }
    if (!mlJointsRotationTypeGate(*reader, mlRoles)) {
        return withdraw();
    }
    if (!mlUnstorableComponentGate(*reader, mlRoles)) {
        return withdraw();
    }
    if (!mlScattersSharingAComponentGate(*reader, mlRoles, alloc)) {
        return withdraw();
    }
    // Only a merge has joints to resolve the pairings against before the
    // definition pass; a fresh import assigns them all.
    if (merge && !mlJointsPairingGate(*reader, mlRoles, cfrag, reader->getLODCount(), alloc)) {
        return withdraw();
    }

    // One transaction from the first write: the fragment is captured here
    // and restored when a later pass refuses, so false means the fragment
    // is as it was (a restore that refuses says so, and the fragment must
    // be discarded).
    auto snapshot = pma::makeScoped<trio::MemoryStream>(memRes);
    if (fragment.save(snapshot.get()).status != dna3::Status::Ok) {
        passRefused("importDNABytes", "capturing the fragment");
        return withdraw();
    }
    const auto restore = [&fragment, &snapshot, &withdraw]() {
        snapshot->seek(0);
        if (!fragment.load(snapshot.get()).supported()) {
            std::fprintf(stderr,
                         "importDNABytes: reloading the capture refused after a pass did; the fragment is "
                         "unusable and must be discarded\n");
        }
        return withdraw();
    };
    if (!merge && !remapToDatabaseIdOf(fragment, reader->getDBName())) {
        std::fprintf(stderr,
                     "importDNABytes: remapping the empty fragment to the database id of the DNA's database name refused; "
                     "the import refuses\n");
        return withdraw();
    }
    // The formats that authored earlier keep their numbering before this
    // import adds an object; DNA's source entry is the import's first fact.
    if (!materializeIndexOrders(fragment, alloc) || !dnaSourceToDNA3(*reader, *reader, fragment, alloc) ||
        !dnaDescriptorToDNA3(*reader, fragment, merge, alloc)) {
        return restore();
    }
    if (!dnaDefinitionToDNA3(*reader, fragment, report, alloc)) {
        return restore();
    }
    {
        // Control identities upsert (resolve-or-assign) before any behavior
        // pass: every pass resolves `[raw|psd|ml|rbf]` control indices to
        // PIDs via the recorded DNA lists. The ML layer is DNA-exclusive,
        // so it authors its (empty-on-merge) tables either way.
        const auto controlOwners = computeControlOwnerLods(*reader, pma::PolyAllocator<char>{memRes});
        const auto deadPoseOutputs = deadSharedPoseOutputsOf(*reader, cfrag, report, alloc);
        const auto rdfListed = impl::rdfListedPSDControls(cfrag, reader->getLODCount(), alloc);
        if (!dnaControlIdentitiesToDNA3(*reader, mlRoles, controlOwners, deadPoseOutputs, fragment, alloc)) {
            return restore();
        }
        if (!dnaMLBehaviorToDNA3(*reader, mlRoles, reader->getLODCount(), reader->getMeshCount(), fragment, report, alloc)) {
            return restore();
        }
        if (!impl::placeRDFListedPSDControls(fragment, rdfListed, "importDNABytes", alloc)) {
            return restore();
        }
        const bool rbfOk = rbfAuthored ? dnaRBFEnrichToDNA3(*reader,
                                                            reader->getLODCount(),
                                                            reader->getPSDCount(),
                                                            deadPoseOutputs,
                                                            rbf,
                                                            fragment,
                                                            report,
                                                            alloc)
                                       : dnaRBFBehaviorToDNA3(*reader,
                                                              reader->getLODCount(),
                                                              reader->getPSDCount(),
                                                              deadPoseOutputs,
                                                              fragment,
                                                              rbf,
                                                              report,
                                                              alloc);
        if (!rbfOk) {
            return restore();
        }
        if (!dnaBehaviorToDNA3(*reader, *reader, fragment, reader->getLODCount(), report, alloc)) {
            return restore();
        }
        if (!dnaJointBehaviorMetadataToDNA3(*reader, *reader, fragment, report, alloc)) {
            return restore();
        }
        if (!dnaTwistSwingBehaviorToDNA3(*reader, *reader, fragment, report, alloc)) {
            return restore();
        }
        // The passes above were the last to resolve DNA indices through the
        // DNA RBF control list; the DNA export enumerates it, and an emptied
        // control is absent from DNA.
        eraseNullFormatOrderSlots(fragment, Format::DNA, dna3::objects::RBFControl, alloc);
    }
    if (!dnaGeometryToDNA3(*reader, *reader, reader->getLODCount(), fragment, report, alloc)) {
        return restore();
    }

    // Import-as-merge: always record DNA's enumeration order for the
    // types both formats can assign (exporters prefer it; the ordinal fallback
    // stays exact for everything else).
    if (!recordDNAFormatOrder(*reader, rbf, fragment, alloc)) {
        return restore();
    }

    // Placement convergence: re-derive control owners from the merged
    // fragment's consumers and move any control to its canonical chunk; on
    // a merge that corrects controls the first importer placed with less
    // information.
    const auto rehomed = impl::rehomeToCanonicalOwners(fragment, Format::DNA, alloc);
    if (rehomed.refused != 0u || !impl::reportApartGUIToRawEntries("importDNABytes", rehomed)) {
        return restore();
    }
    impl::reportRaisedControls(report, cfrag, rehomed, alloc);
    if (!impl::reportGUIToRawOrder(report,
                                   "DNA",
                                   impl::dnaGUIToRawList(*reader, alloc),
                                   impl::legacyGUIToRawListOf(cfrag, Format::DNA, alloc),
                                   alloc)) {
        std::fprintf(stderr,
                     "importDNABytes: the DNA's GUI-to-raw list states one GUI control's entries for one raw control "
                     "in two runs with only entries of controls of other units between them - the evaluator reads a run "
                     "as one interval group and the per-LOD units would join the two; refusing to convert\n");
        return restore();
    }
    // Driver joints DNA leaves unlisted gain the LODs their referrers are active at.
    const Format importer = Format::DNA;
    if (impl::authorDriverActivity(fragment, &importer, report, alloc) != impl::DriverVerdict::Applied) {
        return restore();
    }
    if (!dnaMLControlNamesToDNA3(*reader, fragment, report, alloc)) {
        return restore();
    }
    if (!pruneFormatUnits(fragment, alloc)) {
        std::fprintf(stderr,
                     "importDNABytes: dropping what the conversion's units state as the fragment derives it refused; the "
                     "import refuses\n");
        return restore();
    }
    reportListedShort(*reader, cfrag, report, alloc);
    if (!runImportPasses(fragment, config, report, memRes)) {
        return restore();
    }
    return true;
}

}  // namespace

bool influenceLengthGate(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    // dna3GeometryToDNA's own selection: the skins of the meshes DNA
    // enumerates, at the chunk of each LOD it writes.
    const auto meshPidToGlobal = buildDNAMeshPidToGlobal(fragment, alloc);
    const ChunkLODs meshChunks{fragment, dna3::units::meshIdTable, alloc};
    const std::uint32_t numLODs = resolveNumLODs(fragment);
    for (std::uint32_t L = 0; L <= numLODs; ++L) {
        const auto skins = fragment.meshSkins(meshChunks.ownChunkOf(L)).skins();
        for (std::uint32_t s = 0; s < skins.length(); ++s) {
            const auto mesh = meshPidToGlobal.find(skins[s].meshId());
            if (mesh == meshPidToGlobal.end()) {
                continue;
            }
            const auto lengths = skins[s].influenceLengths();
            const auto past =
                std::find_if(lengths.begin(), lengths.end(), [](std::uint32_t length) { return length > kIndexListSpan; });
            if (past == lengths.end()) {
                continue;
            }
            std::fprintf(stderr,
                         "exportDNAStream: vertex %llu of mesh %u carries %u skin influences, past the %u "
                         "legacy DNA's writer takes; the export refuses\n",
                         static_cast<unsigned long long>(past - lengths.begin()),
                         static_cast<unsigned>(mesh->second),
                         static_cast<unsigned>(*past),
                         static_cast<unsigned>(kIndexListSpan));
            return false;
        }
    }
    return true;
}

bool importDNABytes(av::ConstArrayView<char> dnaBytes,
                    dna3::Fragment* fragment,
                    Report* report,
                    const ImportConfig* config,
                    pma::MemoryResource* memRes) {
    if (fragment == nullptr) {
        std::fprintf(stderr, "importDNABytes: no fragment; the import refuses\n");
        return false;
    }
    if (!importConfigGate("importDNABytes", config) || !importTargetGate("importDNABytes", *fragment)) {
        return false;
    }
    Report ownReport{memRes};
    return dnaBytesToDNA3Fragment(dnaBytes, *fragment, report != nullptr ? *report : ownReport, config, memRes);
}

namespace {

// The finest LOD the fragment holds a unit for: the least last LOD a held
// unit's LODs reach (dna3algo::lodsOf) below the axis - a load from LOD k on
// holds no unit whose LODs end before k; `numLODs` when it holds none. A
// Singleton is active at every LOD and a unit of no LOD at none below the axis:
// neither counts.
struct FinestHeldLOD final : n2io::Enumerator {
    class LastLOD final : public dna3algo::LODRangeEnumerator {
    public:
        bool visit(const dna3::LODRange& range) override {
            last = range.last;
            held = true;
            return true;
        }

        std::uint32_t last = 0u;
        bool held = false;
    };

    FinestHeldLOD(const dna3::Fragment& fragment_, std::uint16_t numLODs) :
        fragment{&fragment_},
        lod{numLODs} {
    }

    bool visit(n2io::Unit unit) override {
        LastLOD lastLOD;
        const dna3algo::Result read =
            dna3algo::lodsOf(*fragment, n2io::UnitKey{unit.type(), unit.version(), unit.id()}, &lastLOD);
        if (read.status == dna3algo::Status::Ok && lastLOD.held && lastLOD.last < lod) {
            lod = static_cast<std::uint16_t>(lastLOD.last);
        }
        return lod != 0u;
    }

    const dna3::Fragment* fragment;
    std::uint16_t lod;
};

Payload dna3FragmentToDNAStream(const dna3::Fragment& fragment,
                                Report* callerReport,
                                const ExportConfig*,
                                pma::MemoryResource* memRes) {
    Report ownReport{memRes};
    Report& report = callerReport != nullptr ? *callerReport : ownReport;
    const pma::PolyAllocator<char> alloc{memRes};
    if (!numControlsGate(fragment, alloc) || !influenceLengthGate(fragment, alloc)) {
        return {};
    }
    const char* unknownConvention = descriptorConventionUnknown(descriptorConventionsOf(fragment));
    if (unknownConvention != nullptr) {
        std::fprintf(stderr,
                     "exportDNAStream: the descriptor's %s names no value legacy DNA can state; the export "
                     "refuses\n",
                     unknownConvention);
        return {};
    }
    // JBM + TwistSwing + RBF + ML need numLODs / numMeshes for their loops.
    const std::uint16_t numLODs = resolveNumLODs(fragment);
    // A fragment holding no unit of a LOD-partitioned type states its whole
    // axis.
    FinestHeldLOD finest{fragment, numLODs};
    fragment.enumerate(&finest);
    const std::uint16_t finestLOD = finest.lod < numLODs ? finest.lod : std::uint16_t{0};
    auto stream = pma::makeScoped<trio::MemoryStream>(memRes);
    auto writer = pma::makeScoped<dna::BinaryStreamWriter>(stream.get(), memRes);

    DNALayersWritten written;
    dna3DescriptorToDNA(fragment, *writer, finestLOD, written, alloc);
    if (!dna3DefinitionToDNA(fragment, *writer, finestLOD, report, alloc) ||
        !dna3BehaviorToDNA(fragment, *writer, finestLOD, report, alloc)) {
        return {};
    }

    // Every slot of DNA's mesh list, dna3GeometryToDNA's numbering, which the
    // definition's gate keeps to 16 bits.
    const std::uint16_t numMeshes = numDNAExportMeshes(fragment, alloc);
    dna3JointBehaviorMetadataToDNA(fragment, *writer, written, alloc);
    if (!dna3TwistSwingBehaviorToDNA(fragment, *writer, report, written, alloc)) {
        return {};
    }
    if (!dna3RBFBehaviorToDNA(fragment, *writer, numLODs, finestLOD, written, report, alloc)) {
        return {};
    }
    if (!dna3MLBehaviorToDNA(fragment, *writer, *writer, numLODs, finestLOD, numMeshes, report, written, alloc)) {
        return {};
    }
    dna3GeometryToDNA(fragment, *writer, numLODs, report, alloc);
    // Stamped last: the file version judges the layers written above.
    dna3HeaderToDNA(fragment, *writer, written, report, alloc);

    writer->write();
    return stream;
}

// Past the 16-bit ML type the writer refuses the fragment and the export
// withdraws what it recorded: no rank is counted there.
bool isRestoredGraphName(const ExportChoices&,
                         const dna3::Fragment& fragment,
                         n2io::UnitKey,
                         n2io::LengthType slot,
                         av::ConstArrayView<char> text) {
    if (text.data() == nullptr) {
        return false;
    }
    const std::size_t legacyLength = sizeof(kRestoredLegacyGraphName) - 1u;
    if (text.size() == legacyLength && std::memcmp(text.data(), kRestoredLegacyGraphName, legacyLength) == 0) {
        return true;
    }
    const auto ids = fragment.mlGraphs().ids();
    if (slot >= ids.length() || ids.length() > std::numeric_limits<std::uint16_t>::max()) {
        return false;
    }
    char name[kRestoredGraphNameCapacity];
    const std::size_t length = restoredGraphName(static_cast<std::uint16_t>(mlTypeOf(ids, slot)), name);
    return text.size() == length && std::memcmp(text.data(), name, length) == 0;
}

struct VertexCount {
    static constexpr bool kGreatest = false;

    template<class TGeometry>
    std::uint32_t operator()(const dna3::Fragment&, const TGeometry& geometry) const {
        return static_cast<std::uint32_t>(geometry.positions().length());
    }
};

struct WrittenUVCount {
    static constexpr bool kGreatest = false;

    template<class TGeometry>
    std::uint32_t operator()(const dna3::Fragment& fragment, const TGeometry& geometry) const {
        const auto pools = geometry.uvs();
        const auto setIds = geometry.uvSetIds();
        const auto sets = fragment.uvSets();
        const auto isUV0 = [&](std::uint32_t s) -> bool {
            const n2io::LengthType at = s < setIds.length() ? sets.ids().slot(setIds[s]) : n2io::kInvalidSlot;
            if (at == n2io::kInvalidSlot || at >= sets.names().length()) {
                return false;
            }
            return isRestoredUVSetName(sets.names()[at]);
        };
        const auto numPools = static_cast<std::uint32_t>(pools.length());
        return numPools != 0u ? static_cast<std::uint32_t>(pools[writtenUVSetOf(numPools, isUV0)].length()) : 0u;
    }
};

// A face the DNA export writes of a later row never shrinks the faces an
// earlier row wrote: the mesh holds as many as the row naming most.
struct FaceCount {
    static constexpr bool kGreatest = true;

    template<class TGeometry>
    std::uint32_t operator()(const dna3::Fragment&, const TGeometry& geometry) const {
        return static_cast<std::uint32_t>(impl::heldFaceCount(geometry));
    }
};

// The count the DNA export writes of `mesh` from every geometry row naming
// it, unit by unit and row by row: a row's non-empty vertex or UV pool
// replaces the one written before it, and the faces stand as
// TCount::kGreatest states; 0 where no row names it. This walk and the two
// below read the units below `unitIdSpan` alone.
template<class TCount>
std::uint32_t writtenMeshCount(const dna3::Fragment& fragment, n2io::PersistentId mesh, n2io::UnitId unitIdSpan, TCount countOf) {
    std::uint32_t written = 0u;
    for (std::uint32_t u = 0u; u < unitIdSpan; ++u) {
        const auto geometries = fragment.meshGeometries(u).geometries();
        for (n2io::LengthType i = 0u; i < geometries.length(); ++i) {
            if (geometries[i].meshId() == mesh) {
                const std::uint32_t count = countOf(fragment, geometries[i]);
                written = TCount::kGreatest ? std::max(written, count) : (count != 0u ? count : written);
            }
        }
    }
    return written;
}

// The skin vertices the DNA export writes of `mesh`: the widest skin lookup
// naming it, each vertex of it written, an empty one too.
std::uint32_t writtenSkinLength(const dna3::Fragment& fragment, n2io::PersistentId mesh, n2io::UnitId unitIdSpan) {
    n2io::LengthType written = 0u;
    for (std::uint32_t u = 0u; u < unitIdSpan; ++u) {
        const auto skins = fragment.meshSkins(u).skins();
        for (n2io::LengthType i = 0u; i < skins.length(); ++i) {
            if (skins[i].meshId() == mesh) {
                written = std::max(written, std::min(skins[i].influenceOffsets().length(), skins[i].influenceLengths().length()));
            }
        }
    }
    return static_cast<std::uint32_t>(written);
}

// The greatest vertex index + 1 the DNA export writes of `mesh`'s
// blend-shape targets, 0 for none: the targets of a channel the export
// writes, each span as far as its pools hold it.
std::uint64_t writtenTargetsEnd(const dna3::Fragment& fragment, n2io::PersistentId mesh, n2io::UnitId unitIdSpan) {
    const auto channelHeld = [&](n2io::PersistentId channel) {
        for (n2io::UnitId chunk = 0u; chunk < unitIdSpan; ++chunk) {
            if (fragment.blendShapeChannels(chunk).ids().slot(channel) != n2io::kInvalidSlot) {
                return true;
            }
        }
        return false;
    };
    std::uint64_t end = 0u;
    for (std::uint32_t u = 0u; u < unitIdSpan; ++u) {
        const auto targets = fragment.blendShapeTargets(u).targets();
        for (n2io::LengthType i = 0u; i < targets.length(); ++i) {
            const auto row = targets[i];
            if (row.meshId() != mesh) {
                continue;
            }
            const auto channels = row.blendShapeChannelIds();
            const auto offsets = row.targetOffsets();
            const auto lengths = row.targetLengths();
            const auto indices = row.vertexIndices();
            const n2io::LengthType poolLength = std::min(indices.length(), row.deltas().length());
            const n2io::LengthType numTargets = std::min(channels.length(), std::min(offsets.length(), lengths.length()));
            for (n2io::LengthType t = 0u; t < numTargets; ++t) {
                if (!channelHeld(channels[t])) {
                    continue;
                }
                const std::uint32_t n = heldLength(offsets[t], lengths[t], poolLength);
                for (std::uint32_t k = 0u; k < n; ++k) {
                    end =
                        std::max<std::uint64_t>(end, std::uint64_t{indices[static_cast<n2io::LengthType>(offsets[t]) + k]} + 1u);
                }
            }
        }
    }
    return end;
}

// numVerticesOf's count of `mesh` over the units below `unitIdSpan`.
MeshNumVertices numVerticesOver(const dna3::Fragment& fragment, n2io::PersistentId mesh, n2io::UnitId unitIdSpan) {
    return numVerticesInOrder([&]() -> std::uint64_t { return writtenMeshCount(fragment, mesh, unitIdSpan, VertexCount{}); },
                              [&]() { return writtenSkinLength(fragment, mesh, unitIdSpan); },
                              [&]() { return writtenTargetsEnd(fragment, mesh, unitIdSpan); });
}

// The DNA import states a mesh's counts by the geometry it reads: what
// the DNA export writes of the mesh restores the stored count where the
// import, reading it, states the same.
template<class TStatedOf>
bool restoresMeshCount(const dna3::Fragment& fragment,
                       n2io::UnitKey unit,
                       n2io::LengthType slot,
                       av::ConstArrayView<char> bytes,
                       TStatedOf statedOf) {
    std::uint32_t stored = 0u;
    const auto ids = fragment.meshes(unit.id).ids();
    if (bytes.data() == nullptr || bytes.size() != sizeof(stored) || slot >= ids.length()) {
        return false;
    }
    std::memcpy(&stored, bytes.data(), sizeof(stored));
    return stored == statedOf(ids[slot]);
}

bool restoresNumVertices(const ExportChoices& choices,
                         const dna3::Fragment& fragment,
                         n2io::UnitKey unit,
                         n2io::LengthType slot,
                         av::ConstArrayView<char> bytes) {
    return restoresMeshCount(fragment, unit, slot, bytes, [&](n2io::PersistentId mesh) {
        return numVerticesOver(fragment, mesh, choices.writtenUnitIdSpan).numVertices;
    });
}

bool restoresNumUVs(const ExportChoices& choices,
                    const dna3::Fragment& fragment,
                    n2io::UnitKey unit,
                    n2io::LengthType slot,
                    av::ConstArrayView<char> bytes) {
    return restoresMeshCount(fragment, unit, slot, bytes, [&](n2io::PersistentId mesh) {
        return writtenMeshCount(fragment, mesh, choices.writtenUnitIdSpan, WrittenUVCount{});
    });
}

bool restoresNumFaces(const ExportChoices& choices,
                      const dna3::Fragment& fragment,
                      n2io::UnitKey unit,
                      n2io::LengthType slot,
                      av::ConstArrayView<char> bytes) {
    return restoresMeshCount(fragment, unit, slot, bytes, [&](n2io::PersistentId mesh) {
        return writtenMeshCount(fragment, mesh, choices.writtenUnitIdSpan, FaceCount{});
    });
}

template<class TText>
bool isText(const TText& text, const char* expected, std::size_t length) {
    return static_cast<std::size_t>(text.length()) == length && (length == 0u || std::memcmp(text.data(), expected, length) == 0);
}

// The text the DNA import states again for the scalar a dna.* key's value
// sets in the DNA export, null for a key the export folds into none.
template<class TText>
const char* restatedScalar(const TText& key, const TText& value, char (&age)[16]) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::size_t length = static_cast<std::size_t>(value.length());
    N2IO_IGNORE_USELESS_CAST_POP
    if (isText(key, "dna.archetype", 13u)) {
        return archetypeToString(archetypeFromString(value.data(), length));
    }
    if (isText(key, "dna.gender", 10u)) {
        return genderToString(genderFromString(value.data(), length));
    }
    if (isText(key, "dna.age", 7u)) {
        // No restated age is as long: the buffer holds the value whole.
        if (length >= sizeof(age)) {
            return "";
        }
        char digits[16] = {};
        if (length != 0u) {
            std::memcpy(digits, value.data(), length);
        }
        std::snprintf(age, sizeof(age), "%u", static_cast<unsigned>(static_cast<std::uint16_t>(std::atoi(digits))));
        return age;
    }
    return nullptr;
}

template<class TText, class TOther>
bool isSameText(const TText& text, const TOther& other) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    return isText(text, other.data(), static_cast<std::size_t>(other.length()));
    N2IO_IGNORE_USELESS_CAST_POP
}

// The DNA export writes the first pair of a key outside the dna.* keys,
// which the DNA import gives back as it stands; folds the first
// dna.archetype, dna.gender or dna.age pair into a scalar the import states
// again as a pair, the same where the value is the text it states; and
// writes the first dna.name pair's value as the rig's name, which the
// import states as the asset name and no pair, the same where the asset
// name is that value. A later pair of a key is restored where the first
// is and its value is the first's; no key or value past the shorter of the
// two columns is written.
bool restoresMetadataPair(const ExportChoices& choices,
                          const dna3::Fragment& fragment,
                          n2io::UnitKey unit,
                          n2io::LengthType slot,
                          av::ConstArrayView<char> bytes) {
    const auto desc = fragment.descriptor();
    const auto keys = desc.metadataKeys();
    const auto values = desc.metadataValues();
    if (slot >= keys.length() || slot >= values.length()) {
        return false;
    }
    const auto key = keys[slot];
    for (n2io::LengthType i = 0u; i < slot; ++i) {
        if (isSameText(keys[i], key)) {
            return isSameText(values[i], values[slot]) && restoresMetadataPair(choices, fragment, unit, i, bytes);
        }
    }
    if (key.length() < 4u || std::memcmp(key.data(), "dna.", 4u) != 0) {
        return true;
    }
    if (isText(key, "dna.name", 8u)) {
        return isSameText(desc.assetName(), values[slot]);
    }
    char age[16];
    const char* restated = restatedScalar(key, values[slot], age);
    return restated != nullptr && isText(values[slot], restated, std::strlen(restated));
}

// The asset name stands where no dna.name pair's value replaces it.
bool restoresAssetName(const ExportChoices&,
                       const dna3::Fragment& fragment,
                       n2io::UnitKey,
                       n2io::LengthType,
                       av::ConstArrayView<char>) {
    const auto desc = fragment.descriptor();
    const auto keys = desc.metadataKeys();
    const auto values = desc.metadataValues();
    const auto n = keys.length() < values.length() ? keys.length() : values.length();
    for (n2io::LengthType i = 0u; i < n; ++i) {
        if (isText(keys[i], "dna.name", 8u)) {
            const auto name = values[i];
            N2IO_IGNORE_USELESS_CAST_PUSH
            return isText(desc.assetName(), name.data(), static_cast<std::size_t>(name.length()));
            N2IO_IGNORE_USELESS_CAST_POP
        }
    }
    return true;
}

// The DNA export writes the DNA's entries of the conversion's units and the
// DNA import records them again; another format's entry it writes nothing
// of.
bool isDNAFormatEntry(const ExportChoices&,
                      const dna3::Fragment& fragment,
                      n2io::UnitKey unit,
                      n2io::LengthType slot,
                      av::ConstArrayView<char>) {
    return formatEntryOf(fragment, unit.type, slot, Format::DNA);
}

// The DNA export writes the units its index lists number objects at.
ExportChoices dnaExportChoices(const dna3::Fragment& fragment, const ExportConfig&, pma::MemoryResource* memRes) {
    return ExportChoices{impl::legacyGUIToRawMappingOf(fragment, Format::DNA, pma::PolyAllocator<char>{memRes}),
                         0u,
                         listedUnitIdSpan(fragment, Format::DNA),
                         statesImportedLODSets(fragment, memRes)};
}

const Restored kNeutralScaleRestored{&kRestoredNeutralScale, sizeof(kRestoredNeutralScale), nullptr};
const Restored kNeutralScaleAttributesRestored{&kRestoredNeutralScaleAttributes,
                                               sizeof(kRestoredNeutralScaleAttributes),
                                               nullptr};
const Restored kScatterDefaultValueRestored{&kRestoredScatterDefaultValue, sizeof(kRestoredScatterDefaultValue), nullptr};
const Restored kGraphNameRestored{nullptr, 0u, isRestoredGraphName};
const Restored kUVSetNameRestored{kRestoredUVSetName, kRestoredUVSetNameLength, nullptr};
const Restored kNumVerticesRestored{nullptr, 0u, restoresNumVertices};
const Restored kNumUVsRestored{nullptr, 0u, restoresNumUVs};
const Restored kNumFacesRestored{nullptr, 0u, restoresNumFaces};
const Restored kDNAFormatEntryRestored{nullptr, 0u, isDNAFormatEntry};
const Restored kMetadataPairRestored{nullptr, 0u, restoresMetadataPair};
const Restored kAssetNameRestored{nullptr, 0u, restoresAssetName};

}  // namespace

MeshNumVertices numVerticesOf(const dna3::Fragment& fragment, n2io::PersistentId mesh) {
    return numVerticesOver(fragment, mesh, fragment.unitIdSpan());
}

const HeldColumn kDNAHeld[] = {
    {dna3::units::fragmentMetadata, "nextOrdinalByObjectType", nullptr},  // the fragment's ordinal counters: no datum of the rig
    {dna3::units::descriptor, "databaseName", nullptr},
    {dna3::units::descriptor, "assetName", &kAssetNameRestored},
    {dna3::units::descriptor, "metadataKeys", &kMetadataPairRestored},
    {dna3::units::descriptor, "metadataValues", &kMetadataPairRestored},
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
    {dna3::units::descriptor, "fragmentName", &kNeverWritten},
    {dna3::units::jointIdTable, "slotMap", &kCarriedAtWrittenUnits},
    {dna3::units::jointIdTable, "names", &kCarriedAtWrittenUnits},
    {dna3::units::jointIdTable, "parentIds", &kCarriedAtWrittenUnits},
    {dna3::units::jointIdTable, "neutralTranslations", &kCarriedAtWrittenUnits},
    {dna3::units::jointIdTable, "neutralRotations", &kCarriedAtWrittenUnits},
    {dna3::units::jointIdTable, "neutralTranslationAttributes", &kCarriedAtWrittenUnits},
    {dna3::units::jointIdTable, "neutralRotationAttributes", &kCarriedAtWrittenUnits},
    {dna3::units::jointIdTable, "neutralScales", &kNeutralScaleRestored},
    {dna3::units::jointIdTable, "neutralScaleAttributes", &kNeutralScaleAttributesRestored},
    {dna3::units::deltaBlock, "entries", nullptr},
    {dna3::units::guiControlIdTable, "slotMap", &kCarriedAtWrittenUnits},
    {dna3::units::guiControlIdTable, "names", &kCarriedAtWrittenUnits},
    {dna3::units::guiControlIdTable, "minValues", &kNeverWritten},
    {dna3::units::guiControlIdTable, "maxValues", &kNeverWritten},
    {dna3::units::guiIdTable, "slotMap", nullptr},
    {dna3::units::guiIdTable, "names", &kNeverWritten},
    {dna3::units::guiToRawMapping, "entries", &impl::kGUIToRawEntryRestored},
    {dna3::units::rawControlIdTable, "slotMap", &kCarriedAtWrittenUnits},
    {dna3::units::rawControlIdTable, "names", &kCarriedAtWrittenUnits},
    {dna3::units::rawControlIdTable, "minValues", &kNeverWritten},
    {dna3::units::rawControlIdTable, "maxValues", &kNeverWritten},
    {dna3::units::rawControlIdTable, "flags", &kNeverWritten},
    {dna3::units::blendShapeChannelIdTable, "slotMap", &kCarriedAtWrittenUnits},
    {dna3::units::blendShapeChannelIdTable, "names", &kCarriedAtWrittenUnits},
    {dna3::units::blendShapeChannelIdTable, "controlIds", &kCarriedAtWrittenUnits},
    {dna3::units::meshBlendShapeChannelMapping, "entries", nullptr},
    {dna3::units::animatedMapIdTable, "slotMap", &kCarriedAtWrittenUnits},
    {dna3::units::animatedMapIdTable, "names", &kCarriedAtWrittenUnits},
    {dna3::units::animatedMapIdTable, "textureMapIds", &kNeverWritten},
    {dna3::units::animatedMapIdTable, "textureMaskIds", &kNeverWritten},
    {dna3::units::animatedMapMapping, "entries", nullptr},
    {dna3::units::psdControlIdTable, "slotMap", &kCarriedAtWrittenUnits},
    {dna3::units::psdControlIdTable, "names", &kNeverWritten},
    {dna3::units::psdControlIdTable, "inputControlIds", &kCarriedAtWrittenUnits},
    {dna3::units::psdControlIdTable, "multipliers", &kCarriedAtWrittenUnits},
    {dna3::units::meshIdTable, "slotMap", &kCarriedAtWrittenUnits},
    {dna3::units::meshIdTable, "names", &kCarriedAtWrittenUnits},
    {dna3::units::meshIdTable, "numVertices", &kNumVerticesRestored},
    {dna3::units::meshIdTable, "numUVs", &kNumUVsRestored},
    {dna3::units::meshIdTable, "numFaces", &kNumFacesRestored},
    {dna3::units::meshIdTable, "maxInfluencesPerVertex", &kCarriedAtWrittenUnits},
    {dna3::units::meshIdTable, "flags", &kNeverWritten},
    {dna3::units::meshGeometry, "entries", &kCarriedAtWrittenUnits},
    {dna3::units::meshSkin, "entries", &kCarriedAtWrittenUnits},
    {dna3::units::blendShapeTargets, "entries", &kCarriedAtWrittenUnits},
    {dna3::units::twistIdTable, "slotMap", nullptr},
    {dna3::units::twistIdTable, "axes", nullptr},
    {dna3::units::twistIdTable, "inputJointIds", nullptr},
    {dna3::units::twistIdTable, "outputJointIds", nullptr},
    {dna3::units::twistIdTable, "blendWeights", nullptr},
    {dna3::units::twistIdTable, "forms", nullptr},  // TwistSwingFormNotConsumerForm
    {dna3::units::twistIdTable, "names", &kUnheld},
    {dna3::units::swingIdTable, "slotMap", nullptr},
    {dna3::units::swingIdTable, "axes", nullptr},
    {dna3::units::swingIdTable, "inputJointIds", nullptr},
    {dna3::units::swingIdTable, "outputJointIds", nullptr},
    {dna3::units::swingIdTable, "blendWeights", nullptr},
    {dna3::units::swingIdTable, "forms", nullptr},  // TwistSwingFormNotConsumerForm
    {dna3::units::swingIdTable, "names", &kUnheld},
    {dna3::units::rbfControlIdTable, "slotMap", &kCarriedAtWrittenUnits},
    {dna3::units::rbfControlIdTable, "names", &kCarriedAtWrittenUnits},
    {dna3::units::rbfPoseIdTable, "slotMap", &kCarriedAtWrittenUnits},
    {dna3::units::rbfPoseIdTable, "names", &kCarriedAtWrittenUnits},
    {dna3::units::rbfPoseIdTable, "scales", &kCarriedAtWrittenUnits},
    {dna3::units::rbfPoseIdTable, "inputControlIds", &kCarriedAtWrittenUnits},
    {dna3::units::rbfPoseIdTable, "outputRBFControlIds", &kCarriedAtWrittenUnits},
    {dna3::units::rbfPoseIdTable, "outputControlWeights", &kCarriedAtWrittenUnits},
    {dna3::units::rbfSolverIdTable, "slotMap", &kCarriedAtWrittenUnits},
    {dna3::units::rbfSolverIdTable, "names", &kCarriedAtWrittenUnits},
    {dna3::units::rbfSolverIdTable, "solverTypes", &kCarriedAtWrittenUnits},
    {dna3::units::rbfSolverIdTable, "distanceMethods", &kCarriedAtWrittenUnits},
    {dna3::units::rbfSolverIdTable, "functionTypes", &kCarriedAtWrittenUnits},
    {dna3::units::rbfSolverIdTable, "normalizeMethods", &kCarriedAtWrittenUnits},
    {dna3::units::rbfSolverIdTable, "automaticRadiusModes", &kCarriedAtWrittenUnits},
    {dna3::units::rbfSolverIdTable, "axes", &kCarriedAtWrittenUnits},
    {dna3::units::rbfSolverIdTable, "radii", &kCarriedAtWrittenUnits},
    {dna3::units::rbfSolverIdTable, "weightThresholds", &kCarriedAtWrittenUnits},
    {dna3::units::rbfSolverIdTable, "jointIds", &kCarriedAtWrittenUnits},
    {dna3::units::rbfSolverIdTable, "attributes", &kCarriedAtWrittenUnits},
    {dna3::units::rbfSolverIdTable, "rbfPoseIds", &kCarriedAtWrittenUnits},
    {dna3::units::rbfSolverIdTable, "deltas", &kCarriedAtWrittenUnits},
    {dna3::units::mlControlIdTable, "slotMap", &kCarriedAtWrittenUnits},
    {dna3::units::mlControlIdTable, "names", &kCarriedAtWrittenUnits},
    {dna3::units::mlNetwork, "entries", &kCarriedAtWrittenUnits},  // layers.numInputs: restated by the weights written
    {dna3::units::mlGather, "entries", &kCarriedAtWrittenUnits},
    {dna3::units::mlWeightedSum, "entries", &kCarriedAtWrittenUnits},
    {dna3::units::mlControlScatter, "entries.mlOperationId", &kCarriedAtWrittenUnits},
    {dna3::units::mlControlScatter, "entries.outputMLControlIds", &kCarriedAtWrittenUnits},
    {dna3::units::mlControlScatter, "entries.sourceIndices", &kCarriedAtWrittenUnits},
    {dna3::units::mlControlScatter, "entries.defaultValues", &kScatterDefaultValueRestored},
    {dna3::units::mlGraphIdTable, "slotMap", nullptr},
    {dna3::units::mlGraphIdTable, "names", &kGraphNameRestored},
    {dna3::units::mlOperationIdTable, "slotMap", &kCarriedAtWrittenUnits},
    {dna3::units::mlOperationIdTable, "mlGraphIds", &kCarriedAtWrittenUnits},
    {dna3::units::mlOperationIdTable, "types", &kCarriedAtWrittenUnits},
    {dna3::units::mlOperationIdTable, "meshRegionIds", &kCarriedAtWrittenUnits},
    {dna3::units::mlOperationIdTable, "dependencyOperationIds", &kCarriedAtWrittenUnits},
    {dna3::units::mlOperationIdTable, "names", &kNeverWritten},
    {dna3::units::uvSetIdTable, "slotMap", nullptr},
    {dna3::units::uvSetIdTable, "names", &kUVSetNameRestored},
    {dna3::units::deltaGroupIdTable, "slotMap", nullptr},
    {dna3::units::deltaGroupIdTable, "names", &kNeverWritten},
    {dna3::units::meshRegionIdTable, "slotMap", &kCarriedAtWrittenUnits},
    {dna3::units::meshRegionIdTable, "names", &kCarriedAtWrittenUnits},
    {dna3::units::meshRegionIdTable, "meshIds", &kCarriedAtWrittenUnits},
    {dna3::units::meshRegionIdTable, "splitMapIds", &kNeverWritten},
    {dna3::units::mlTransformScatter,
     "entries",
     &kCarriedAtWrittenUnits},  // rotationMeasure: the export refuses another than the descriptor's;
                                // translationMeasure: the export refuses another than the descriptor's
    {format::FormatSourceUnit::type(), "formatTags", &kDNAFormatEntryRestored},
    {format::FormatSourceUnit::type(), "fileGenerations", &kDNAFormatEntryRestored},
    {format::FormatSourceUnit::type(), "fileVersions", &kDNAFormatEntryRestored},
    {format::FormatSourceUnit::type(), "databaseMaxLODs", &kDNAFormatEntryRestored},
    {format::FormatSourceUnit::type(), "databaseComplexities", &kDNAFormatEntryRestored},
    {format::FormatOrderUnit::type(), "formatTags", &kDNAFormatEntryRestored},
    {format::FormatOrderUnit::type(), "objectTypes", &kDNAFormatEntryRestored},
    {format::FormatOrderUnit::type(), "orders", &kDNAFormatEntryRestored},
    {format::FormatOrderUnit::type(), "slotNames", &kDNAFormatEntryRestored},
    {format::FormatNameUnit::type(), "objectIds", &kDNAFormatEntryRestored},
    {format::FormatNameUnit::type(), "formatTags", &kDNAFormatEntryRestored},
    {format::FormatNameUnit::type(), "names", &kDNAFormatEntryRestored},
    {format::FormatLODSetUnit::type(), "objectIds", &kDNAFormatEntryRestored},
    {format::FormatLODSetUnit::type(), "formatTags", &kDNAFormatEntryRestored},
    {format::FormatLODSetUnit::type(), "lodSets", &kDNAFormatEntryRestored},
    {dna3::units::expressionIdTable, nullptr, nullptr},
    {dna3::units::expressionPhaseIdTable, nullptr, nullptr},
    {dna3::units::splitJointIdTable, nullptr, nullptr},
    {dna3::units::psdDefinitionIdTable, nullptr, nullptr},
    {dna3::units::jointVisualMetadata, nullptr, nullptr},
    {dna3::units::jointSymmetry, nullptr, nullptr},
    {dna3::units::expressionPhaseMeshDeformation, nullptr, nullptr},
    {dna3::units::meshSymmetry, nullptr, nullptr},
    {dna3::units::splitMapIdTable, nullptr, nullptr},
    {dna3::units::splitMapMask, nullptr, nullptr},
    {dna3::units::textureMapTypeIdTable, nullptr, nullptr},
    {dna3::units::textureMapIdTable, nullptr, nullptr},
    {dna3::units::textureMaskIdTable, nullptr, nullptr},
    {dna3::units::shaderIdTable, nullptr, nullptr},
    {dna3::units::meshShaderAssignment, nullptr, nullptr},
    {dna3::units::transformConstraintIdTable, nullptr, nullptr},
    {dna3::units::directionConstraintIdTable, nullptr, nullptr},
    {dna3::units::extensionControlIdTable, nullptr, nullptr},
    {dna3::units::vocabularyIdTable, nullptr, nullptr},
    {dna3::units::partTypeIdTable, nullptr, nullptr},
    {dna3::units::partRoleIdTable, nullptr, nullptr},
    {dna3::units::partIdTable, nullptr, nullptr},
    {dna3::units::partMembers, nullptr, nullptr},
    {dna3::units::partMemberRoles, nullptr, nullptr},
    {dna3::units::compositionIdTable, nullptr, nullptr},
    {dna3::units::externalObjectIdTable, nullptr, nullptr},
    {dna3::units::mixRegionIdTable, nullptr, nullptr},
    {dna3::units::mixRegionSetIdTable, nullptr, nullptr},
    {dna3::units::skinTransfer, nullptr, nullptr},
    {format::RDFMeshUnit::type(), nullptr, nullptr},
};

const FragmentExport kDNAExport{"exportDNAStream",
                                formatLabel<Format::DNA>,
                                dna3FragmentToDNAStream,
                                kDNAHeld,
                                sizeof(kDNAHeld) / sizeof(kDNAHeld[0]),
                                dnaExportChoices};

bool exportDNAStream(const dna3::Fragment& fragment,
                     dna3::BoundedIOStream* output,
                     Report* report,
                     const ExportConfig* config,
                     pma::MemoryResource* memRes) {
    return exportFragment(kDNAExport, fragment, output, report, config, memRes);
}

}  // namespace dna3tools
