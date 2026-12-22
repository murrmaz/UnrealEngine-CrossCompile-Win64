// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
//
// Legacy-RDF -> dna3::Fragment import. Must stay in a separate TU from the
// DNA converters.

#include <dna3tools/Convert.h>

#include "dna3tools/Activity.h"
#include "dna3tools/DNAConversion.h"
#include "dna3tools/DescriptorConventions.h"
#include "dna3tools/DriverActivity.h"
#include "dna3tools/FormatOrder.h"
#include "dna3tools/GUIToRaw.h"
#include "dna3tools/Ids.h"
#include "dna3tools/ImportPasses.h"
#include "dna3tools/Loss.h"
#include "dna3tools/MergeGuard.h"
#include "dna3tools/PSDInputs.h"
#include "dna3tools/RDFConversion.h"
#include "dna3tools/RDFMeshes.h"
#include "dna3tools/Rehome.h"
#include "dna3tools/ReportAccess.h"

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Views.h>
#include <dna3/types/Aliases.h>
#include <dna3algo/LODs.h>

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
#include <vector>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3tools {

std::size_t pairsBothListsState(std::size_t length, std::size_t parallelLength) {
    return length < parallelLength ? length : parallelLength;
}

std::size_t pairsBothListsState(const char* record,
                                std::uint16_t index,
                                const char* list,
                                std::size_t length,
                                const char* parallel,
                                std::size_t parallelLength,
                                Report::Code code,
                                Report& report) {
    if (length != parallelLength) {
        char note[192];
        std::snprintf(note,
                      sizeof(note),
                      "%s %u: lists %zu %s but %zu %s; the pairs both lists state are stored",
                      record,
                      static_cast<unsigned>(index),
                      length,
                      list,
                      parallelLength,
                      parallel);
        addNote(report, code, note);
    }
    return pairsBothListsState(length, parallelLength);
}

tdm::axis_dir axisDirFromRDF(rdf::Direction d) {
    return static_cast<tdm::axis_dir>(d);
}

rdf::Direction axisDirToRDF(tdm::axis_dir d) {
    return static_cast<rdf::Direction>(d);
}

dna3::TranslationMeasure translationMeasureFromRDF(rdf::TranslationUnit u) {
    switch (u) {
    case rdf::TranslationUnit::cm:
        return dna3::TranslationMeasure::CM;
    case rdf::TranslationUnit::m:
        return dna3::TranslationMeasure::M;
    }
    return dna3::TranslationMeasure::Invalid;
}

rdf::TranslationUnit translationMeasureToRDF(dna3::TranslationMeasure u) {
    return u == dna3::TranslationMeasure::M ? rdf::TranslationUnit::m : rdf::TranslationUnit::cm;
}

dna3::RotationMeasure rotationMeasureFromRDF(rdf::RotationUnit u) {
    switch (u) {
    case rdf::RotationUnit::degrees:
        return dna3::RotationMeasure::Degree;
    case rdf::RotationUnit::radians:
        return dna3::RotationMeasure::Radian;
    }
    return dna3::RotationMeasure::Invalid;
}

rdf::RotationUnit rotationMeasureToRDF(dna3::RotationMeasure u) {
    return u == dna3::RotationMeasure::Radian ? rdf::RotationUnit::radians : rdf::RotationUnit::degrees;
}

static_assert(static_cast<int>(rdf::RotationSequence::xyz) == static_cast<int>(tdm::rot_seq::xyz) &&
                  static_cast<int>(rdf::RotationSequence::xzy) == static_cast<int>(tdm::rot_seq::xzy) &&
                  static_cast<int>(rdf::RotationSequence::yxz) == static_cast<int>(tdm::rot_seq::yxz) &&
                  static_cast<int>(rdf::RotationSequence::yzx) == static_cast<int>(tdm::rot_seq::yzx) &&
                  static_cast<int>(rdf::RotationSequence::zxy) == static_cast<int>(tdm::rot_seq::zxy) &&
                  static_cast<int>(rdf::RotationSequence::zyx) == static_cast<int>(tdm::rot_seq::zyx),
              "rdf::RotationSequence must share tdm::rot_seq's values");
static_assert(static_cast<int>(rdf::RotationDirection::positive) == static_cast<int>(tdm::rot_dir::positive) &&
                  static_cast<int>(rdf::RotationDirection::negative) == static_cast<int>(tdm::rot_dir::negative),
              "rdf::RotationDirection must share tdm::rot_dir's values");

tdm::rot_seq rotationSequenceFromRDF(rdf::RotationSequence s) {
    return static_cast<tdm::rot_seq>(s);
}

rdf::RotationSequence rotationSequenceToRDF(tdm::rot_seq s) {
    return static_cast<rdf::RotationSequence>(s);
}

tdm::rot_sign rotationSignsFromRDF(const rdf::RotationSign& s) {
    return tdm::rot_sign{static_cast<tdm::rot_dir>(s.x), static_cast<tdm::rot_dir>(s.y), static_cast<tdm::rot_dir>(s.z)};
}

rdf::RotationSign rotationSignsToRDF(const tdm::rot_sign& s) {
    return rdf::RotationSign{static_cast<rdf::RotationDirection>(s.x),
                             static_cast<rdf::RotationDirection>(s.y),
                             static_cast<rdf::RotationDirection>(s.z)};
}

dna3::FaceWinding faceWindingFromRDF(rdf::FaceWindingOrder w) {
    switch (w) {
    case rdf::FaceWindingOrder::ccw:
        return dna3::FaceWinding::CCW;
    case rdf::FaceWindingOrder::cw:
        return dna3::FaceWinding::CW;
    }
    return dna3::FaceWinding::Invalid;
}

rdf::FaceWindingOrder faceWindingToRDF(dna3::FaceWinding w) {
    return w == dna3::FaceWinding::CW ? rdf::FaceWindingOrder::cw : rdf::FaceWindingOrder::ccw;
}

const char* rdfDescriptorConventionUnknown(const rdf::DescriptorReader& reader) {
    const auto rdfCs = reader.getCoordinateSystem();
    const DescriptorConventions conventions{
        translationMeasureFromRDF(reader.getTranslationUnit()),
        rotationMeasureFromRDF(reader.getRotationUnit()),
        tdm::coord_sys{axisDirFromRDF(rdfCs.xAxis), axisDirFromRDF(rdfCs.yAxis), axisDirFromRDF(rdfCs.zAxis)},
        rotationSequenceFromRDF(reader.getRotationSequence()),
        rotationSignsFromRDF(reader.getRotationSign()),
        faceWindingFromRDF(reader.getFaceWindingOrder())};
    return descriptorConventionUnknown(conventions);
}

dna3::ExpressionType expressionTypeFromRDF(rdf::ExpressionType t, bool computes) {
    switch (t) {
    case rdf::ExpressionType::Main:
    case rdf::ExpressionType::Split:
    case rdf::ExpressionType::Complex:
    case rdf::ExpressionType::RBFPose:
        return computes ? dna3::ExpressionType::Computed : dna3::ExpressionType::Authored;
    case rdf::ExpressionType::Target:
        return dna3::ExpressionType::Authored;
    case rdf::ExpressionType::Corrective:
        return dna3::ExpressionType::Computed;
    case rdf::ExpressionType::Unspecified:
    default:
        return dna3::ExpressionType::Invalid;
    }
}

static bool listsPhase(n2io::Buffer<const n2io::PersistentId> column, const n2io::PersistentId& phase) {
    const auto length = column.length();
    for (n2io::LengthType i = 0; i < length; ++i) {
        if (column[i] == phase) {
            return true;
        }
    }
    return false;
}

// The phase a Split chain from `slot` ends in: each Split's first input,
// resolved through the table, until a phase that is not a Split;
// kInvalidSlot when a link is missing or the table's length of steps is
// exhausted (a cycle).
static n2io::LengthType splitChainEnd(const dna3::ExpressionPhases<dna3::ReadOnly>& phases, n2io::LengthType slot) {
    const auto phaseIds = phases.ids();
    const auto functionTypes = phases.functionTypes();
    const auto inputPhaseIds = phases.inputPhaseIds();
    const auto steps = phaseIds.length();
    for (n2io::LengthType step = 0; step < steps; ++step) {
        if (slot >= functionTypes.length() || functionTypes[slot] != dna3::ExpressionFunctionType::Split) {
            return slot;
        }
        if (slot >= inputPhaseIds.length() || inputPhaseIds[slot].length() == 0u) {
            return n2io::kInvalidSlot;
        }
        slot = phaseIds.slot(inputPhaseIds[slot][0]);
        if (slot == n2io::kInvalidSlot) {
            return slot;
        }
    }
    return n2io::kInvalidSlot;
}

// The shape RDF's Subtract carries.
static bool twoInputCombine(n2io::Buffer<const n2io::PersistentId> inputs, n2io::Buffer<const float> multipliers) {
    return inputs.length() == 2u && multipliers.length() == 2u;
}

rdf::ExpressionType leafTypeOf(n2io::ObjectType driver) {
    if (driver == dna3::objects::PSDControl) {
        return rdf::ExpressionType::Corrective;
    }
    if (driver == dna3::objects::RBFControl) {
        return rdf::ExpressionType::RBFPose;
    }
    return rdf::ExpressionType::Main;
}

rdf::ExpressionType expressionTypeToRDF(const dna3::Fragment& fragment, const n2io::PersistentId& expression) {
    const auto expressions = fragment.expressions();
    const auto slot = expressions.ids().slot(expression);
    const auto types = expressions.types();
    const auto lists = expressions.expressionPhaseIds();
    if (slot == n2io::kInvalidSlot || slot >= types.length() || slot >= lists.length()) {
        return rdf::ExpressionType::Unspecified;
    }
    const auto type = types[slot];
    if (type != dna3::ExpressionType::Authored && type != dna3::ExpressionType::Computed) {
        return rdf::ExpressionType::Unspecified;
    }
    const auto list = lists[slot];
    const auto phases = fragment.expressionPhases();
    const auto phaseIds = phases.ids();
    const auto functionTypes = phases.functionTypes();
    const auto inputPhaseIds = phases.inputPhaseIds();
    const auto multipliers = phases.multipliers();
    const auto driving = phases.drivingControlIds();
    const auto definitions = fragment.psdDefinitions();
    const auto complexIds = definitions.complexExpressionPhaseIds();
    const auto targetIds = definitions.targetExpressionPhaseIds();
    const auto correctiveIds = definitions.correctiveExpressionPhaseIds();
    const auto length = list.length();
    // The membership that counts, carried as the RDF type it names; a
    // complex list blocks a later phase's target or corrective list.
    auto membership = rdf::ExpressionType::Unspecified;
    bool splitIntoCorrective = false;
    bool combineWithInputs = false;
    bool everyCombineSubtracts = true;
    bool split = false;
    // The kind of control driving every listed phase, when they share one.
    auto driver = n2io::ObjectType{};
    bool oneDriver = length != 0u;
    for (n2io::LengthType i = 0; i < length; ++i) {
        const auto phase = phaseIds.slot(list[i]);
        if (phase == n2io::kInvalidSlot) {
            oneDriver = false;
            continue;
        }
        if (membership == rdf::ExpressionType::Unspecified) {
            membership = listsPhase(complexIds, list[i])      ? rdf::ExpressionType::Complex
                         : listsPhase(targetIds, list[i])     ? rdf::ExpressionType::Target
                         : listsPhase(correctiveIds, list[i]) ? rdf::ExpressionType::Corrective
                                                              : rdf::ExpressionType::Unspecified;
        }
        if (phase < functionTypes.length()) {
            const auto functionType = functionTypes[phase];
            if (functionType == dna3::ExpressionFunctionType::Split) {
                split = true;
                const auto end = splitChainEnd(phases, phase);
                splitIntoCorrective =
                    splitIntoCorrective ||
                    (end != n2io::kInvalidSlot && listsPhase(correctiveIds, entryAt(phaseIds, end, n2io::PersistentId{})));
            }
            const auto inputs = entryAt(inputPhaseIds, phase, n2io::Buffer<const n2io::PersistentId>{});
            if (functionType == dna3::ExpressionFunctionType::Combine && inputs.length() != 0u) {
                const auto weights = entryAt(multipliers, phase, n2io::Buffer<const float>{});
                combineWithInputs = true;
                everyCombineSubtracts = everyCombineSubtracts && twoInputCombine(inputs, weights) && std::signbit(weights[1]);
            }
        }
        const auto kind = phase < driving.length() ? driving[phase].objectType() : n2io::ObjectType{};
        oneDriver = oneDriver && (i == 0u || kind == driver);
        driver = kind;
    }
    if (membership == rdf::ExpressionType::Target) {
        return rdf::ExpressionType::Target;
    }
    if (membership == rdf::ExpressionType::Corrective || splitIntoCorrective) {
        return rdf::ExpressionType::Corrective;
    }
    if (type == dna3::ExpressionType::Computed && combineWithInputs) {
        return membership == rdf::ExpressionType::Unspecified && everyCombineSubtracts ? rdf::ExpressionType::Corrective
                                                                                       : rdf::ExpressionType::Complex;
    }
    if (split) {
        return rdf::ExpressionType::Split;
    }
    return oneDriver ? leafTypeOf(driver) : rdf::ExpressionType::Main;
}

pma::Vector<std::uint8_t> phasedOwnRecordsRDFReadsRegionsOf(const dna3::Fragment& fragment,
                                                            const pma::PolyAllocator<char>& alloc) {
    const auto expressions = fragment.expressions();
    const auto ids = expressions.ids();
    const auto lists = expressions.expressionPhaseIds();
    N2IO_IGNORE_USELESS_CAST_PUSH
    pma::Vector<std::uint8_t> read(static_cast<std::size_t>(ids.length()), std::uint8_t{0}, alloc);
    // A reference to the first phase of an expression listing several is
    // one to its own record.
    auto phasedOf = impl::makeHashed<impl::PidIndexMap>(alloc);
    for (n2io::LengthType g = 0; g < ids.length() && g < lists.length(); ++g) {
        if (lists[g].length() > 1u) {
            const std::uint32_t index = static_cast<std::uint32_t>(g);
            phasedOf.emplace(lists[g][0], index);
            read[static_cast<std::size_t>(g)] =
                expressionTypeToRDF(fragment, ids[g]) == rdf::ExpressionType::Main ? std::uint8_t{1} : std::uint8_t{0};
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    if (phasedOf.empty()) {
        return read;
    }
    const auto phases = fragment.expressionPhases();
    const auto phaseIds = phases.ids();
    const auto functionTypes = phases.functionTypes();
    const auto inputPhaseIds = phases.inputPhaseIds();
    for (n2io::LengthType g = 0; g < ids.length() && g < lists.length(); ++g) {
        const auto slot = lists[g].length() != 0u ? phaseIds.slot(lists[g][0]) : n2io::kInvalidSlot;
        if (slot == n2io::kInvalidSlot || slot >= functionTypes.length() || slot >= inputPhaseIds.length() ||
            functionTypes[slot] != dna3::ExpressionFunctionType::Split || inputPhaseIds[slot].length() == 0u) {
            continue;
        }
        const auto source = phasedOf.find(inputPhaseIds[slot][0]);
        if (source != phasedOf.end() && read[source->second] == 0u &&
            expressionTypeToRDF(fragment, ids[g]) == rdf::ExpressionType::Split) {
            read[source->second] = std::uint8_t{1};
        }
    }
    const auto complexIds = fragment.psdDefinitions().complexExpressionPhaseIds();
    for (n2io::LengthType d = 0; d < complexIds.length(); ++d) {
        const auto slot = phaseIds.slot(complexIds[d]);
        if (slot == n2io::kInvalidSlot || slot >= functionTypes.length() || slot >= inputPhaseIds.length() ||
            functionTypes[slot] != dna3::ExpressionFunctionType::Combine) {
            continue;
        }
        const auto inputs = inputPhaseIds[slot];
        for (n2io::LengthType k = 0; k < inputs.length(); ++k) {
            const auto source = phasedOf.find(inputs[k]);
            if (source != phasedOf.end() && read[source->second] == 0u &&
                expressionTypeToRDF(fragment, ids[source->second]) != rdf::ExpressionType::Corrective) {
                read[source->second] = std::uint8_t{1};
            }
        }
    }
    return read;
}

bool rdfFunctionComputes(rdf::ExpressionFunctionType t) {
    return t == rdf::ExpressionFunctionType::Split || t == rdf::ExpressionFunctionType::Subtract ||
           t == rdf::ExpressionFunctionType::Sum;
}

dna3::ExpressionFunctionType expressionFunctionTypeFromRDF(rdf::ExpressionFunctionType t) {
    switch (t) {
    case rdf::ExpressionFunctionType::NoOperation:
    case rdf::ExpressionFunctionType::Subtract:
    case rdf::ExpressionFunctionType::Sum:
    case rdf::ExpressionFunctionType::Phase:
        return dna3::ExpressionFunctionType::Combine;
    case rdf::ExpressionFunctionType::Split:
        return dna3::ExpressionFunctionType::Split;
    case rdf::ExpressionFunctionType::Unspecified:
    default:
        return dna3::ExpressionFunctionType::Invalid;
    }
}

rdf::ExpressionFunctionType expressionFunctionTypeToRDF(dna3::ExpressionFunctionType type,
                                                        n2io::Buffer<const n2io::PersistentId> inputs,
                                                        n2io::Buffer<const float> multipliers,
                                                        rdf::ExpressionType expressionType) {
    switch (type) {
    case dna3::ExpressionFunctionType::Combine:
        if (inputs.length() == 0u) {
            return rdf::ExpressionFunctionType::NoOperation;
        }
        if (expressionType == rdf::ExpressionType::Corrective && twoInputCombine(inputs, multipliers)) {
            return rdf::ExpressionFunctionType::Subtract;
        }
        return rdf::ExpressionFunctionType::Sum;
    case dna3::ExpressionFunctionType::Split:
        return rdf::ExpressionFunctionType::Split;
    case dna3::ExpressionFunctionType::Invalid:
    default:
        return rdf::ExpressionFunctionType::Unspecified;
    }
}

dna3::DeformationType deformationTypeFromRDF(rdf::DeformationType d) {
    switch (d) {
    case rdf::DeformationType::JointsOnly:
        return dna3::DeformationType::JointsOnly;
    case rdf::DeformationType::BlendShapesOnly:
        return dna3::DeformationType::BlendShapesOnly;
    case rdf::DeformationType::JointsAndBlendShapes:
        return dna3::DeformationType::JointsAndBlendShapes;
    case rdf::DeformationType::Unspecified:
    default:
        return dna3::DeformationType::Invalid;
    }
}

rdf::DeformationType deformationTypeToRDF(dna3::DeformationType d) {
    switch (d) {
    case dna3::DeformationType::JointsOnly:
        return rdf::DeformationType::JointsOnly;
    case dna3::DeformationType::BlendShapesOnly:
        return rdf::DeformationType::BlendShapesOnly;
    case dna3::DeformationType::JointsAndBlendShapes:
        return rdf::DeformationType::JointsAndBlendShapes;
    case dna3::DeformationType::Invalid:
    default:
        return rdf::DeformationType::Unspecified;
    }
}

// The kinds two listings of one mesh deform it by together; Unspecified
// adds none.
static rdf::DeformationType deformedTogether(rdf::DeformationType a, rdf::DeformationType b) {
    if (a == rdf::DeformationType::Unspecified) {
        return b;
    }
    return b == rdf::DeformationType::Unspecified || b == a ? a : rdf::DeformationType::JointsAndBlendShapes;
}

void foldMeshDeformations(pma::Vector<RDFMeshDeformation>& main, const pma::Vector<RDFMeshDeformation>& phase) {
    std::size_t at = 0;
    for (const RDFMeshDeformation& listing : phase) {
        while (at < main.size() && main[at].mesh < listing.mesh) {
            ++at;
        }
        if (at == main.size() || main[at].mesh != listing.mesh) {
            main.insert(main.begin() + static_cast<std::ptrdiff_t>(at), listing);
        } else {
            main[at].type = deformedTogether(main[at].type, listing.type);
        }
    }
}

dna3::RBFSolverType rbfSolverTypeFromRDF(rdf::RBFSolverType t) {
    switch (t) {
    case rdf::RBFSolverType::Additive:
        return dna3::RBFSolverType::Additive;
    case rdf::RBFSolverType::Interpolative:
        return dna3::RBFSolverType::Interpolative;
    case rdf::RBFSolverType::Unspecified:
    default:
        return dna3::RBFSolverType::Invalid;
    }
}

rdf::RBFSolverType rbfSolverTypeToRDF(dna3::RBFSolverType t) {
    switch (t) {
    case dna3::RBFSolverType::Additive:
        return rdf::RBFSolverType::Additive;
    case dna3::RBFSolverType::Interpolative:
        return rdf::RBFSolverType::Interpolative;
    case dna3::RBFSolverType::Invalid:
    default:
        return rdf::RBFSolverType::Unspecified;
    }
}

dna3::RBFDistanceMethod rbfDistanceMethodFromRDF(rdf::RBFDistanceMethod m) {
    switch (m) {
    case rdf::RBFDistanceMethod::Euclidean:
        return dna3::RBFDistanceMethod::Euclidean;
    case rdf::RBFDistanceMethod::Quaternion:
        return dna3::RBFDistanceMethod::Quaternion;
    case rdf::RBFDistanceMethod::SwingAngle:
        return dna3::RBFDistanceMethod::SwingAngle;
    case rdf::RBFDistanceMethod::TwistAngle:
        return dna3::RBFDistanceMethod::TwistAngle;
    case rdf::RBFDistanceMethod::Unspecified:
    default:
        return dna3::RBFDistanceMethod::Invalid;
    }
}

rdf::RBFDistanceMethod rbfDistanceMethodToRDF(dna3::RBFDistanceMethod m) {
    switch (m) {
    case dna3::RBFDistanceMethod::Euclidean:
        return rdf::RBFDistanceMethod::Euclidean;
    case dna3::RBFDistanceMethod::Quaternion:
        return rdf::RBFDistanceMethod::Quaternion;
    case dna3::RBFDistanceMethod::SwingAngle:
        return rdf::RBFDistanceMethod::SwingAngle;
    case dna3::RBFDistanceMethod::TwistAngle:
        return rdf::RBFDistanceMethod::TwistAngle;
    case dna3::RBFDistanceMethod::Invalid:
    default:
        return rdf::RBFDistanceMethod::Unspecified;
    }
}

dna3::RBFFunctionType rbfFunctionTypeFromRDF(rdf::RBFFunctionType f) {
    switch (f) {
    case rdf::RBFFunctionType::Gaussian:
        return dna3::RBFFunctionType::Gaussian;
    case rdf::RBFFunctionType::Exponential:
        return dna3::RBFFunctionType::Exponential;
    case rdf::RBFFunctionType::Linear:
        return dna3::RBFFunctionType::Linear;
    case rdf::RBFFunctionType::Cubic:
        return dna3::RBFFunctionType::Cubic;
    case rdf::RBFFunctionType::Quintic:
        return dna3::RBFFunctionType::Quintic;
    case rdf::RBFFunctionType::Unspecified:
    default:
        return dna3::RBFFunctionType::Invalid;
    }
}

rdf::RBFFunctionType rbfFunctionTypeToRDF(dna3::RBFFunctionType f) {
    switch (f) {
    case dna3::RBFFunctionType::Gaussian:
        return rdf::RBFFunctionType::Gaussian;
    case dna3::RBFFunctionType::Exponential:
        return rdf::RBFFunctionType::Exponential;
    case dna3::RBFFunctionType::Linear:
        return rdf::RBFFunctionType::Linear;
    case dna3::RBFFunctionType::Cubic:
        return rdf::RBFFunctionType::Cubic;
    case dna3::RBFFunctionType::Quintic:
        return rdf::RBFFunctionType::Quintic;
    case dna3::RBFFunctionType::Invalid:
    default:
        return rdf::RBFFunctionType::Unspecified;
    }
}

dna3::JointAttribute rotationRepresentationFromRDF(rdf::JointAttributeRepresentation r) {
    switch (r) {
    case rdf::JointAttributeRepresentation::Quaternion:
        return dna3::JointAttribute::QuaternionX;
    case rdf::JointAttributeRepresentation::EulerAngles:
    case rdf::JointAttributeRepresentation::Vector:
    case rdf::JointAttributeRepresentation::Unspecified:
    default:
        return dna3::JointAttribute::EulerX;
    }
}

rdf::JointAttributeRepresentation rotationRepresentationToRDF(dna3::JointAttribute r) {
    return inFamily(r, dna3::JointAttribute::QuaternionX, 4u) ? rdf::JointAttributeRepresentation::Quaternion
                                                              : rdf::JointAttributeRepresentation::EulerAngles;
}

// The driver row attributes of an RDF input category: the family's
// components in wire order, a rotation in the family the input's
// representation names; none for Unspecified.
struct FamilyRows {
    const dna3::JointAttribute* attributes;
    std::uint32_t length;
};

static FamilyRows familyRowsOf(rdf::JointAttributeType category, rdf::JointAttributeRepresentation representation) {
    static const dna3::JointAttribute kTranslation[] = {dna3::JointAttribute::TranslationX,
                                                        dna3::JointAttribute::TranslationY,
                                                        dna3::JointAttribute::TranslationZ};
    static const dna3::JointAttribute kEuler[] = {dna3::JointAttribute::EulerX,
                                                  dna3::JointAttribute::EulerY,
                                                  dna3::JointAttribute::EulerZ};
    static const dna3::JointAttribute kQuaternion[] = {dna3::JointAttribute::QuaternionX,
                                                       dna3::JointAttribute::QuaternionY,
                                                       dna3::JointAttribute::QuaternionZ,
                                                       dna3::JointAttribute::QuaternionW};
    static const dna3::JointAttribute kScale[] = {dna3::JointAttribute::ScaleX,
                                                  dna3::JointAttribute::ScaleY,
                                                  dna3::JointAttribute::ScaleZ};
    switch (category) {
    case rdf::JointAttributeType::Translation:
        return FamilyRows{kTranslation, 3u};
    case rdf::JointAttributeType::Rotation:
        return rotationRepresentationFromRDF(representation) == dna3::JointAttribute::QuaternionX ? FamilyRows{kQuaternion, 4u}
                                                                                                  : FamilyRows{kEuler, 3u};
    case rdf::JointAttributeType::Scale:
        return FamilyRows{kScale, 3u};
    case rdf::JointAttributeType::Unspecified:
    default:
        return FamilyRows{nullptr, 0u};
    }
}

rdf::JointAttributeType jointAttributeTypeOf(dna3::JointAttribute attribute) {
    switch (attribute) {
    case dna3::JointAttribute::TranslationX:
    case dna3::JointAttribute::TranslationY:
    case dna3::JointAttribute::TranslationZ:
        return rdf::JointAttributeType::Translation;
    case dna3::JointAttribute::EulerX:
    case dna3::JointAttribute::EulerY:
    case dna3::JointAttribute::EulerZ:
    case dna3::JointAttribute::QuaternionX:
    case dna3::JointAttribute::QuaternionY:
    case dna3::JointAttribute::QuaternionZ:
    case dna3::JointAttribute::QuaternionW:
        return rdf::JointAttributeType::Rotation;
    case dna3::JointAttribute::ScaleX:
    case dna3::JointAttribute::ScaleY:
    case dna3::JointAttribute::ScaleZ:
        return rdf::JointAttributeType::Scale;
    case dna3::JointAttribute::Invalid:
    default:
        return rdf::JointAttributeType::Unspecified;
    }
}

bool rdfDescriptorToDNA3(const rdf::DescriptorReader& reader, std::uint16_t numLODs, dna3::Fragment& fragment, bool merge) {
    // The FIRST importer owns the shared descriptor fields. The caller
    // determines `merge` BEFORE any unit is authored: detecting it here would
    // misread the units earlier import steps already materialised.
    auto desc = fragment.descriptor();

    // The convention fields (units, coordinate system) are NEVER stashed as
    // KVs - they are live schema data the coordinate-system converter
    // rewrites, and a stale overlay would pair converted data with
    // pre-conversion conventions on export.
    const auto dbName = reader.getDBName();
    const auto coordinateSystem = [&reader]() {
        const auto rdfCs = reader.getCoordinateSystem();
        return tdm::coord_sys{axisDirFromRDF(rdfCs.xAxis), axisDirFromRDF(rdfCs.yAxis), axisDirFromRDF(rdfCs.zAxis)};
    };
    if (!merge) {
        if (dna3algo::setLODRanges(&fragment, numLODs).status != dna3algo::Status::Ok) {
            std::fprintf(stderr,
                         "importRDFBytes: the RDF declares %u LODs, a count the DNA3 descriptor refuses; the "
                         "import refuses\n",
                         static_cast<unsigned>(numLODs));
            return false;
        }

        if (!writeStringToBuffer(desc.databaseName(), dbName)) {
            return passRefused("importRDFBytes", "authoring the RDF's database name into the DNA3 descriptor");
        }

        if (!desc.setTranslationMeasure(translationMeasureFromRDF(reader.getTranslationUnit())) ||
            !desc.setRotationMeasure(rotationMeasureFromRDF(reader.getRotationUnit())) ||
            !desc.setCoordinateSystem(coordinateSystem()) ||
            !desc.setRotationSequence(rotationSequenceFromRDF(reader.getRotationSequence())) ||
            !desc.setRotationSigns(rotationSignsFromRDF(reader.getRotationSign())) ||
            !desc.setFaceWindingOrder(faceWindingFromRDF(reader.getFaceWindingOrder()))) {
            return passRefused("importRDFBytes", "authoring the RDF's conventions into the DNA3 descriptor");
        }
    } else {
        // A convention the first importer left unauthored did not gate this
        // source and is adopted from it: the merged data follows it, and the
        // export would otherwise state a default in its place.
        if ((desc.translationMeasure() == dna3::TranslationMeasure::Invalid &&
             !desc.setTranslationMeasure(translationMeasureFromRDF(reader.getTranslationUnit()))) ||
            (desc.rotationMeasure() == dna3::RotationMeasure::Invalid &&
             !desc.setRotationMeasure(rotationMeasureFromRDF(reader.getRotationUnit()))) ||
            (!desc.coordinateSystem().valid<float>() && !desc.setCoordinateSystem(coordinateSystem())) ||
            (!rotationSignsAuthored(desc.rotationSigns()) &&
             !desc.setRotationSigns(rotationSignsFromRDF(reader.getRotationSign()))) ||
            (desc.faceWindingOrder() == dna3::FaceWinding::Invalid &&
             !desc.setFaceWindingOrder(faceWindingFromRDF(reader.getFaceWindingOrder())))) {
            return passRefused("importRDFBytes", "authoring the RDF's conventions into the DNA3 descriptor");
        }
    }

    return true;
}

// The parent `hierarchy` states for joint `g`: 0xFFFF, the legacy DNA
// reader's answer too, where the array stops short of it.
static std::uint16_t rdfJointParent(av::ConstArrayView<std::uint16_t> hierarchy, std::uint16_t g) {
    return g < hierarchy.size() ? hierarchy[g] : std::uint16_t{0xFFFFu};
}

namespace {

// RDF's listing of each of its `numObjects` objects of one kind, ascending: the
// LODs whose list, `indicesOf(lod)`, names the object. A malformed list may
// name an object twice, or an index past the count, which names none.
template<class TIndicesOf>
pma::Vector<pma::Vector<n2io::UnitId>> rdfListings(std::uint16_t numLODs,
                                                   std::uint16_t numObjects,
                                                   TIndicesOf indicesOf,
                                                   const pma::PolyAllocator<char>& alloc) {
    auto listings = impl::makeVec<pma::Vector<n2io::UnitId>>(alloc);
    listings.resize(numObjects);
    for (std::uint16_t lod = 0; lod < numLODs; ++lod) {
        const auto indices = indicesOf(lod);
        for (std::size_t i = 0; i < indices.size(); ++i) {
            if (indices[i] >= numObjects) {
                continue;
            }
            auto& listing = listings[indices[i]];
            if (listing.empty() || listing.back() != lod) {
                listing.push_back(lod);
            }
        }
    }
    return listings;
}

}  // namespace

bool rdfJointToDNA3(const rdf::RigDefinitionReader& reader, dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numLODs = reader.getLODCount();
    const std::uint16_t numJoints = reader.getJointCount();
    const std::uint16_t kNoLODChunk = numLODs;
    const std::uint32_t kTotalLods = numLODs + 1u;

    const auto jointSet =
        rdfListings(numLODs, numJoints, [&reader](std::uint16_t lod) { return reader.getLODJointIndices(lod); }, alloc);

    // Import-as-merge: pair when a first importer authored the joints,
    // author from scratch into empty tables otherwise.
    const n2io::UnitId unitIdSpan = unitIdSpanOf(fragment, numLODs);
    const bool jointsAuthored = countAcrossLods([&](std::uint32_t L) { return asConst(fragment).joints(L); }, unitIdSpan) != 0u;
    if (jointsAuthored) {
        // Joints already exist (authored by the DNA importer). Pair RDF's
        // enumeration against them by name first, leftovers by ordinal; the
        // canonical spelling stays (first importer wins) and RDF's deviating
        // spellings go to RDF's format names. RDF-owned visual metadata
        // (radii/colors) is authored at the paired rows; PIDs, parents and
        // LOD placement stay untouched.
        const dna3::Fragment& cfrag = fragment;
        const auto resolved = resolveExistingPids(
            cfrag,
            Format::RDF,
            dna3::objects::Joint,
            [&](std::uint32_t L) { return cfrag.joints(L); },
            numJoints,
            [&](std::uint16_t i) { return reader.getJointName(i); },
            alloc);
        auto gOfLo = impl::makeHashed<impl::KeyIndexMap>(alloc);  // pid.lo unique per fragment
        gOfLo.reserve(resolved.size());
        for (std::uint16_t g = 0; g < numJoints; ++g) {
            gOfLo.emplace(resolved[g].lo, g);
        }
        for (n2io::UnitId chunk = 0u; chunk < chunkSpanOf(cfrag); ++chunk) {
            const auto n = cfrag.joints(chunk).ids().length();
            if (n == 0u)
                continue;
            // The names read below are shaped to the ids first.
            if (!fragment.joints(chunk).names().resize(n)) {
                return passRefused("rdfJointToDNA3", "shaping a LOD's joint names");
            }
            // Resize every array before binding views: a later resize can relocate an earlier one's payload.
            if (!fragment.jointVisualMetadata(chunk).jointIds().resize(n) ||
                !fragment.jointVisualMetadata(chunk).colors().resize(n) ||
                !fragment.jointVisualMetadata(chunk).radii().resize(n)) {
                return passRefused("rdfJointToDNA3", "shaping a LOD's joint visual metadata");
            }
            {
                auto vm = fragment.jointVisualMetadata(chunk);
                auto owners = vm.jointIds();
                auto colors = vm.colors();
                auto radii = vm.radii();
                for (n2io::LengthType s = 0; s < n; ++s) {
                    owners[s] = cfrag.joints(chunk).ids()[s];
                    const auto it = gOfLo.find(cfrag.joints(chunk).ids()[s].lo);
                    if (it == gOfLo.end())
                        continue;
                    const auto c = reader.getJointColor(static_cast<std::uint16_t>(it->second));
                    colors[s] = tdm::fvec3{c.x, c.y, c.z};
                    radii[s] = reader.getJointRadius(static_cast<std::uint16_t>(it->second));
                }
            }
            // The name record mutates the format-name unit: never hold joint
            // buffers across recordFormatName, refetch per iteration.
            for (n2io::LengthType s = 0; s < n; ++s) {
                const auto pid = cfrag.joints(chunk).ids()[s];
                const auto it = gOfLo.find(pid.lo);
                if (it == gOfLo.end())
                    continue;
                const auto nm = reader.getJointName(static_cast<std::uint16_t>(it->second));
                const auto cur = cfrag.joints(chunk).names()[s];
                const bool same = cur.length() == static_cast<n2io::LengthType>(nm.size()) &&
                                  (nm.size() == 0u || std::memcmp(cur.data(), nm.data(), nm.size()) == 0);
                if (!same) {
                    recordFormatName(fragment, Format::RDF, pid, impl::makeString(nm.data(), nm.size(), alloc));
                }
            }
        }

        // RDF's joint listings where they deviate from the paired joints'
        // placement.
        {
            for (n2io::UnitId chunk = 0u; chunk < chunkSpanOf(cfrag); ++chunk) {
                const auto n = cfrag.joints(chunk).ids().length();
                for (n2io::LengthType s = 0; s < n; ++s) {
                    const auto pid = cfrag.joints(chunk).ids()[s];
                    const auto it = gOfLo.find(pid.lo);
                    if (it == gOfLo.end()) {
                        continue;
                    }
                    if (!recordListing(fragment,
                                       Format::RDF,
                                       dna3::units::jointIdTable,
                                       chunk,
                                       numLODs,
                                       pid,
                                       jointSet[it->second])) {
                        std::fprintf(stderr,
                                     "rdfJointToDNA3: recording RDF's LOD listing of joint %u as its LOD set refused; the "
                                     "import refuses\n",
                                     static_cast<unsigned>(it->second));
                        return false;
                    }
                }
            }
        }
        return true;
    }

    // ownerLod(g) = the greatest LOD listing joint g, the chunk of no LOD for
    // one no LOD lists.
    pma::Vector<std::int32_t> ownerLod(numJoints, static_cast<std::int32_t>(kNoLODChunk), alloc);
    for (std::uint16_t g = 0; g < numJoints; ++g) {
        if (!jointSet[g].empty()) {
            ownerLod[g] = static_cast<std::int32_t>(jointSet[g].back());
        }
    }

    const ChunkLODs chunks{asConst(fragment), dna3::units::jointIdTable, alloc};
    if (!chunks.everyLODHasOwnerChunk()) {
        return passRefused("rdfJointToDNA3", "placing the joints at the chunks stating their LODs");
    }

    // Pass 1: assign PIDs in flat rdf-g order.
    pma::Vector<std::int32_t> globalToOwnerLod(numJoints, -1, alloc);
    pma::Vector<std::int32_t> globalToLocalSlot(numJoints, -1, alloc);
    pma::Vector<std::uint16_t> perLodLen(kTotalLods, 0, alloc);
    for (std::uint16_t g = 0; g < numJoints; ++g) {
        const auto L = static_cast<std::uint16_t>(ownerLod[g]);
        auto joints = fragment.joints(chunks.ownerChunkOf(L));
        const std::uint16_t slot = perLodLen[L];
        auto ids = joints.ids();
        auto names = joints.names();
        if (!ids.resize(slot + 1u) || !names.resize(slot + 1u)) {  // assigns the next-ordinal PID
            return passRefused("rdfJointToDNA3", "assigning a joint's id");
        }
        const auto nm = reader.getJointName(g);
        if (!writeStringToBuffer(names[slot], nm.data(), nm.size())) {
            return passRefused("rdfJointToDNA3", "authoring a joint's name");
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

    // Pass 2: parents[]. Parent may live in a coarser LOD's slot map. Every
    // unit id of the axis gets its joints unit, an empty one where it places
    // no joint.
    const auto hier = reader.getJointHierarchy();
    for (std::uint32_t lod = 0; lod < kTotalLods; ++lod) {
        const auto& globals = perLodGlobals[lod];
        auto joints = fragment.joints(chunks.ownerChunkOf(lod));
        auto ids = joints.ids();
        auto parents = joints.parentIds();
        if (!parents.resize(static_cast<n2io::LengthType>(globals.size()))) {
            return passRefused("rdfJointToDNA3", "shaping a LOD's joint parents");
        }
        for (std::size_t i = 0; i < globals.size(); ++i) {
            const std::uint16_t g = globals[i];
            const std::uint16_t pg = rdfJointParent(hier, g);
            if (pg == g || pg >= numJoints || globalToOwnerLod[pg] < 0) {
                parents[static_cast<std::uint32_t>(i)] = ids[static_cast<std::uint32_t>(i)];
                continue;
            }
            const auto parentLod = static_cast<std::uint32_t>(globalToOwnerLod[pg]);
            const auto parentSlot = static_cast<std::uint32_t>(globalToLocalSlot[pg]);
            const auto parentIds = fragment.joints(chunks.ownerChunkOf(parentLod)).ids();
            parents[static_cast<std::uint32_t>(i)] = parentIds[parentSlot];
        }
    }

    // Pass 3: JointVisualMetadata, one row per joint of the chunk in slot
    // order, owned by the joint. radii: 1 float/joint; colors: one RGB
    // record/joint, matching RDF's native float precision.
    for (std::uint32_t lod = 0; lod < kTotalLods; ++lod) {
        const auto& globals = perLodGlobals[lod];
        if (globals.empty()) {
            continue;
        }
        const auto n = static_cast<n2io::LengthType>(globals.size());
        const n2io::UnitId chunk = chunks.ownerChunkOf(lod);
        if (!fragment.jointVisualMetadata(chunk).jointIds().resize(n) ||
            !fragment.jointVisualMetadata(chunk).colors().resize(n) || !fragment.jointVisualMetadata(chunk).radii().resize(n)) {
            return passRefused("rdfJointToDNA3", "shaping a LOD's joint visual metadata");
        }
        auto vm = fragment.jointVisualMetadata(chunk);
        auto owners = vm.jointIds();
        auto colors = vm.colors();
        auto radii = vm.radii();
        const auto ids = asConst(fragment).joints(chunk).ids();
        for (std::size_t i = 0; i < globals.size(); ++i) {
            const std::uint16_t g = globals[i];
            const auto c = reader.getJointColor(g);
            owners[static_cast<std::uint32_t>(i)] = ids[static_cast<std::uint32_t>(i)];
            colors[static_cast<std::uint32_t>(i)] = tdm::fvec3{c.x, c.y, c.z};
            radii[static_cast<std::uint32_t>(i)] = reader.getJointRadius(g);
        }
    }

    // Pass 4: RDF's joint listings where they deviate from the joints'
    // placement.
    for (std::uint32_t lod = 0; lod < kTotalLods; ++lod) {
        const auto& globals = perLodGlobals[lod];
        for (std::size_t slot = 0; slot < globals.size(); ++slot) {
            const auto pid = asConst(fragment).joints(chunks.ownerChunkOf(lod)).ids()[slot];
            if (!recordListing(fragment,
                               Format::RDF,
                               dna3::units::jointIdTable,
                               chunks.ownerChunkOf(lod),
                               numLODs,
                               pid,
                               jointSet[globals[slot]])) {
                std::fprintf(stderr,
                             "rdfJointToDNA3: recording RDF's LOD listing of joint %u as its LOD set refused; the import "
                             "refuses\n",
                             static_cast<unsigned>(globals[slot]));
                return false;
            }
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

// Record a name-only flavour's deviating RDF spellings: rows pair by name
// first, leftovers by ordinal; canonical names stay untouched. `flat` maps
// flavour ordinal -> RDF flat index. Template (not generic lambda): view type
// varies per flavour under C++11. `getConstView` checks existence: the mutable
// view `getView` would auto-create units at chunks the flavour does not
// populate, so it is asked only of a chunk holding an entry. False where the
// names of such a chunk refuse their shaping to its ids.
template<class GetConstView, class GetView>
bool recordControlFormatNames(const rdf::RigDefinitionReader& reader,
                              dna3::Fragment& fragment,
                              GetConstView getConstView,
                              GetView getView,
                              const pma::Vector<std::uint16_t>& flat,
                              n2io::ObjectType objectType,
                              const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const auto numControls = static_cast<std::uint16_t>(flat.size());
    const auto resolved = resolveExistingPids(
        asConst(fragment),
        Format::RDF,
        objectType,
        getConstView,
        numControls,
        [&](std::uint16_t i) { return reader.getControlName(flat[i]); },
        alloc);
    recordFormatOrder(fragment, Format::RDF, objectType, resolved);
    auto gOfLo = impl::makeHashed<impl::KeyIndexMap>(alloc);
    for (std::uint16_t g = 0; g < numControls; ++g) {
        gOfLo.emplace(resolved[g].lo, g);
    }
    for (n2io::UnitId chunk = 0u; chunk < chunkSpanOf(asConst(fragment)); ++chunk) {
        const auto n = getConstView(chunk).ids().length();
        if (n == 0u)
            continue;
        if (!getView(chunk).names().resize(n)) {
            return false;
        }
        // The name record mutates the format-name unit: refetch per iteration.
        for (n2io::LengthType s = 0; s < n; ++s) {
            const auto pid = getConstView(chunk).ids()[s];
            const auto it = gOfLo.find(pid.lo);
            if (it == gOfLo.end())
                continue;
            const auto nm = reader.getControlName(flat[static_cast<std::size_t>(it->second)]);
            const auto cur = getConstView(chunk).names()[s];
            const bool same = cur.length() == static_cast<n2io::LengthType>(nm.size()) &&
                              (nm.size() == 0u || std::memcmp(cur.data(), nm.data(), nm.size()) == 0);
            if (!same) {
                recordFormatName(fragment, Format::RDF, pid, impl::makeString(nm.data(), nm.size(), alloc));
            }
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool rdfControlToDNA3(const rdf::RigDefinitionReader& reader,
                      dna3::Fragment& fragment,
                      Report& report,
                      const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint32_t kGlobalChunk = rdfGlobalChunk(reader);
    const std::uint16_t numGUIs = reader.getGUIControlCount();

    // Import-as-merge: pair when a first importer authored the control
    // identities, author from scratch into empty tables otherwise.
    const n2io::UnitId unitIdSpan = unitIdSpanOf(fragment, reader.getLODCount());
    const bool controlsAuthored =
        countAcrossLods([&](std::uint32_t L) { return asConst(fragment).guiControls(L); }, unitIdSpan) != 0u ||
        countAcrossLods([&](std::uint32_t L) { return asConst(fragment).rawControls(L); }, unitIdSpan) != 0u;

    // Split RDF's flat control list by ControlType, in flat order: a flavour's k-th occurrence has ordinal k, matching DNA's
    // assignment.
    const std::uint16_t numCtls = reader.getControlCount();
    auto rawIdx = impl::makeVec<std::uint16_t>(alloc);
    auto psdIdx = impl::makeVec<std::uint16_t>(alloc);
    auto mlIdx = impl::makeVec<std::uint16_t>(alloc);
    auto rbfIdx = impl::makeVec<std::uint16_t>(alloc);
    for (std::uint16_t i = 0; i < numCtls; ++i) {
        switch (reader.getControlType(i)) {
        case rdf::ControlType::Raw:
            rawIdx.push_back(i);
            break;
        case rdf::ControlType::PSD:
            psdIdx.push_back(i);
            break;
        case rdf::ControlType::ML:
            mlIdx.push_back(i);
            break;
        case rdf::ControlType::RBF:
            rbfIdx.push_back(i);
            break;
        case rdf::ControlType::Unspecified:
            break;
        default:
            break;
        }
    }
    const auto psdAt = [&](std::uint32_t L) { return asConst(fragment).psdControls(L); };
    const auto mlAt = [&](std::uint32_t L) { return asConst(fragment).mlControls(L); };
    const auto rbfAt = [&](std::uint32_t L) { return asConst(fragment).rbfControls(L); };
    const auto psdOf = [&](std::uint32_t L) { return fragment.psdControls(L); };
    const auto mlOf = [&](std::uint32_t L) { return fragment.mlControls(L); };
    const auto rbfOf = [&](std::uint32_t L) { return fragment.rbfControls(L); };
    if (controlsAuthored) {
        // Merge: DNA already authored control identities (ordinal == DNA control index per
        // flavour) and names, but no min/max/flags or PSD names. RDF is authoritative:
        // enrich in place by ordinal without re-assigning PIDs or touching flavour / LOD placement.

        // GUI: author from/to (DNA leaves them empty) at the paired rows
        // (name first, leftovers by ordinal); deviating RDF spellings go to
        // RDF's format names, canonical names stay untouched.
        {
            const auto resolved = resolveExistingPids(
                asConst(fragment),
                Format::RDF,
                dna3::objects::GUIControl,
                [&](std::uint32_t L) { return asConst(fragment).guiControls(L); },
                numGUIs,
                [&](std::uint16_t i) { return reader.getGUIControlName(i); },
                alloc);
            auto gOfLo = impl::makeHashed<impl::KeyIndexMap>(alloc);
            for (std::uint16_t g = 0; g < numGUIs; ++g) {
                gOfLo.emplace(resolved[g].lo, g);
            }
            for (n2io::UnitId chunk = 0u; chunk < chunkSpanOf(asConst(fragment)); ++chunk) {
                const auto n = asConst(fragment).guiControls(chunk).ids().length();
                if (n == 0u)
                    continue;
                if (!fragment.guiControls(chunk).minValues().resize(n) || !fragment.guiControls(chunk).maxValues().resize(n)) {
                    return passRefused("rdfControlToDNA3", "shaping a LOD's GUI control values");
                }
                {
                    auto gc = fragment.guiControls(chunk);
                    auto mn = gc.minValues();
                    auto mx = gc.maxValues();
                    for (n2io::LengthType s = 0; s < n; ++s) {
                        const auto it = gOfLo.find(asConst(fragment).guiControls(chunk).ids()[s].lo);
                        if (it == gOfLo.end())
                            continue;
                        mn[s] = reader.getGUIControlFromValue(static_cast<std::uint16_t>(it->second));
                        mx[s] = reader.getGUIControlToValue(static_cast<std::uint16_t>(it->second));
                    }
                }
                // The name record mutates the format-name unit: refetch per iteration.
                for (n2io::LengthType s = 0; s < n; ++s) {
                    const auto pid = asConst(fragment).guiControls(chunk).ids()[s];
                    const auto it = gOfLo.find(pid.lo);
                    if (it == gOfLo.end())
                        continue;
                    const auto nm = reader.getGUIControlName(static_cast<std::uint16_t>(it->second));
                    const auto cur = asConst(fragment).guiControls(chunk).names()[s];
                    const bool same = cur.length() == static_cast<n2io::LengthType>(nm.size()) &&
                                      (nm.size() == 0u || std::memcmp(cur.data(), nm.data(), nm.size()) == 0);
                    if (!same) {
                        recordFormatName(fragment, Format::RDF, pid, impl::makeString(nm.data(), nm.size(), alloc));
                    }
                }
            }
            recordFormatOrder(fragment, Format::RDF, dna3::objects::GUIControl, resolved);
        }

        // Raw: author from/to/exported (DNA leaves them empty) at the paired
        // rows, mapping the raw flavour to RDF flat indices; deviating RDF
        // spellings go to RDF's format names.
        {
            const auto numRaws = static_cast<std::uint16_t>(rawIdx.size());
            const auto resolved = resolveExistingPids(
                asConst(fragment),
                Format::RDF,
                dna3::objects::RawControl,
                [&](std::uint32_t L) { return asConst(fragment).rawControls(L); },
                numRaws,
                [&](std::uint16_t i) { return reader.getControlName(rawIdx[i]); },
                alloc);
            auto gOfLo = impl::makeHashed<impl::KeyIndexMap>(alloc);
            for (std::uint16_t g = 0; g < numRaws; ++g) {
                gOfLo.emplace(resolved[g].lo, g);
            }
            for (n2io::UnitId chunk = 0u; chunk < chunkSpanOf(asConst(fragment)); ++chunk) {
                const auto n = asConst(fragment).rawControls(chunk).ids().length();
                if (n == 0u)
                    continue;
                if (!fragment.rawControls(chunk).minValues().resize(n) || !fragment.rawControls(chunk).maxValues().resize(n) ||
                    !fragment.rawControls(chunk).flags().resize(n)) {
                    return passRefused("rdfControlToDNA3", "shaping a LOD's raw control values");
                }
                {
                    auto rc = fragment.rawControls(chunk);
                    auto mn = rc.minValues();
                    auto mx = rc.maxValues();
                    auto fl = rc.flags();
                    for (n2io::LengthType s = 0; s < n; ++s) {
                        const auto it = gOfLo.find(asConst(fragment).rawControls(chunk).ids()[s].lo);
                        if (it == gOfLo.end())
                            continue;
                        const std::uint16_t fi = rawIdx[static_cast<std::size_t>(it->second)];
                        mn[s] = reader.getControlFromValue(fi);
                        mx[s] = reader.getControlToValue(fi);
                        fl[s] = reader.getControlExportedToRig(fi) ? dna3::objectFlags::Exported : 0u;
                    }
                }
                // The name record mutates the format-name unit: refetch per iteration.
                for (n2io::LengthType s = 0; s < n; ++s) {
                    const auto pid = asConst(fragment).rawControls(chunk).ids()[s];
                    const auto it = gOfLo.find(pid.lo);
                    if (it == gOfLo.end())
                        continue;
                    const auto nm = reader.getControlName(rawIdx[static_cast<std::size_t>(it->second)]);
                    const auto cur = asConst(fragment).rawControls(chunk).names()[s];
                    const bool same = cur.length() == static_cast<n2io::LengthType>(nm.size()) &&
                                      (nm.size() == 0u || std::memcmp(cur.data(), nm.data(), nm.size()) == 0);
                    if (!same) {
                        recordFormatName(fragment, Format::RDF, pid, impl::makeString(nm.data(), nm.size(), alloc));
                    }
                }
            }
            recordFormatOrder(fragment, Format::RDF, dna3::objects::RawControl, resolved);
        }

        // PSD / ML / RBF: names only; from/to/exported are the constant 0 / 1 / true these flavours use, so no value columns.
        if (!recordControlFormatNames(reader, fragment, psdAt, psdOf, psdIdx, dna3::objects::PSDControl, alloc)) {
            return passRefused("rdfControlToDNA3", "shaping a LOD's PSD control names");
        }
        if (!recordControlFormatNames(reader, fragment, mlAt, mlOf, mlIdx, dna3::objects::MLControl, alloc)) {
            return passRefused("rdfControlToDNA3", "shaping a LOD's ML control names");
        }
        if (!recordControlFormatNames(reader, fragment, rbfAt, rbfOf, rbfIdx, dna3::objects::RBFControl, alloc)) {
            return passRefused("rdfControlToDNA3", "shaping a LOD's RBF control names");
        }

        // GUI-to-Raw: one mapping per fragment. A first importer's mapping must
        // hold exactly the entries RDF states, those of one raw control in
        // order, and is then RDF's too (recorded under RDF so the RDF export
        // selects it); a disagreeing mapping aborts the import, as does a
        // first DNA importer that stated no entries when RDF states some.
        // From empty, RDF authors the mapping at slot 0 for stated entries
        // and nothing otherwise. Either way the entries are restated as RDF
        // lists them. Control references resolve through the name-first
        // pairing, not ordinals.
        {
            const std::uint16_t numMaps = reader.getGUIToRawCount();
            auto cfg = impl::makeVec<n2io::PersistentId>(alloc);
            const auto guiPid = resolveExistingPids(
                asConst(fragment),
                Format::RDF,
                dna3::objects::GUIControl,
                [&](std::uint32_t L) { return asConst(fragment).guiControls(L); },
                numGUIs,
                [&](std::uint16_t i) { return reader.getGUIControlName(i); },
                alloc);
            const auto rawPid = resolveExistingPids(
                asConst(fragment),
                Format::RDF,
                dna3::objects::RawControl,
                [&](std::uint32_t L) { return asConst(fragment).rawControls(L); },
                static_cast<std::uint16_t>(rawIdx.size()),
                [&](std::uint16_t i) { return reader.getControlName(rawIdx[i]); },
                alloc);
            // RDF's output index counts the raw controls alone, in control
            // order - `rawPid`'s order - not the mixed control list.
            auto stated = impl::makeVec<dna3::GUIToRawMapping>(alloc);
            stated.reserve(numMaps);
            impl::DroppedIndices swapped;
            for (std::uint16_t index = 0; index < numMaps; ++index) {
                const auto guiIdx = reader.getGUIToRawInputIndex(index);
                const auto rawOrdinal = reader.getGUIToRawOutputIndex(index);
                dna3::GUIToRawMapping row{};
                row.guiControlId = (guiIdx < guiPid.size()) ? guiPid[guiIdx] : n2io::PersistentId{};
                row.rawControlId = (rawOrdinal < rawPid.size()) ? rawPid[rawOrdinal] : n2io::PersistentId{};
                if (setBand(&row, reader.getGUIToRawFromValue(index), reader.getGUIToRawToValue(index))) {
                    swapped.add(index);
                }
                row.slope = reader.getGUIToRawSlopeValue(index);
                row.cut = reader.getGUIToRawCutValue(index);
                stated.push_back(row);
            }
            const auto stored = asConst(fragment).guis();
            const auto unnumbered = unnumberedObjects(asConst(fragment), Format::RDF, kGUIToRawControlTypes, alloc);
            if (stored.ids().length() != 0u) {
                const n2io::PersistentId mapping = stored.ids()[0];
                const auto record = impl::numberedGUIToRawEntriesOf(asConst(fragment), mapping, unnumbered, alloc);
                if (!impl::sameGUIToRawEntries(record, stated, alloc)) {
                    std::fprintf(stderr,
                                 "rdfControlToDNA3: merge aborted - RDF's GUI-to-raw mapping (%u entries) disagrees with "
                                 "the already-imported rig's record (%u entries); the pair is not a lossless match\n",
                                 numMaps,
                                 static_cast<unsigned>(record.size()));
                    return false;
                }
                cfg.push_back(mapping);
            } else if (numMaps > 0u) {
                if (formatAuthored(asConst(fragment), Format::DNA)) {
                    std::fprintf(stderr,
                                 "rdfControlToDNA3: merge aborted - RDF's GUI-to-raw mapping (%u entries) disagrees with "
                                 "the already-imported rig's record (0 entries); the pair is not a lossless match\n",
                                 numMaps);
                    return false;
                }
                if (!fragment.guis().ids().resize(1u) || !fragment.guis().names().resize(1u)) {
                    return passRefused("rdfControlToDNA3", "assigning the GUI-to-raw record's id");
                }
                cfg.push_back(asConst(fragment).guis().ids()[0]);
            }
            if (!cfg.empty() && !impl::stateGUIToRawEntries(fragment, cfg[0], stated, unnumbered, alloc)) {
                return passRefused("rdfControlToDNA3", "authoring the GUI-to-raw record's entries");
            }
            if (!cfg.empty()) {
                recordFormatOrder(fragment, Format::RDF, dna3::objects::GUI, cfg);
            }
            reportBandsStatedReversed(report, "guiToRawMapping", swapped);
        }
        return true;
    }
    {
        auto gc = fragment.guiControls(kGlobalChunk);
        auto ids = gc.ids();
        auto names = gc.names();
        auto minVals = gc.minValues();
        auto maxVals = gc.maxValues();
        if (!ids.resize(numGUIs) || !names.resize(numGUIs) || !minVals.resize(numGUIs) || !maxVals.resize(numGUIs)) {
            return passRefused("rdfControlToDNA3", "assigning the GUI control ids");
        }
        for (std::uint16_t i = 0; i < numGUIs; ++i) {
            const auto nm = reader.getGUIControlName(i);
            if (!writeStringToBuffer(names[i], nm.data(), nm.size())) {
                return passRefused("rdfControlToDNA3", "authoring a GUI control's name");
            }
            minVals[i] = reader.getGUIControlFromValue(i);
            maxVals[i] = reader.getGUIControlToValue(i);
        }
    }

    // Raw controls: only ControlType::Raw goes here; PSD / ML / RBF get their own flavour tables below.
    {
        auto rc = fragment.rawControls(kGlobalChunk);
        auto ids = rc.ids();
        auto names = rc.names();
        auto minVals = rc.minValues();
        auto maxVals = rc.maxValues();
        auto exp = rc.flags();
        const auto n = static_cast<n2io::LengthType>(rawIdx.size());
        if (!ids.resize(n) || !names.resize(n) || !minVals.resize(n) || !maxVals.resize(n) || !exp.resize(n)) {
            return passRefused("rdfControlToDNA3", "assigning the raw control ids");
        }
        for (std::size_t k = 0; k < rawIdx.size(); ++k) {
            const std::uint16_t i = rawIdx[k];
            const auto nm = reader.getControlName(i);
            if (!writeStringToBuffer(names[static_cast<std::uint32_t>(k)], nm.data(), nm.size())) {
                return passRefused("rdfControlToDNA3", "authoring a raw control's name");
            }
            minVals[static_cast<std::uint32_t>(k)] = reader.getControlFromValue(i);
            maxVals[static_cast<std::uint32_t>(k)] = reader.getControlToValue(i);
            exp[static_cast<std::uint32_t>(k)] = reader.getControlExportedToRig(i) ? dna3::objectFlags::Exported : 0u;
        }
    }

    // PSD / ML / RBF: store authored names per flavour (runtime buffer order [raw|psd|ml|rbf]);
    // names are not derivable from expression names, so they must be stored to round-trip.
    // from/to/exported are constant (0 / 1 / true) for non-raw controls, so no value columns.
    // A flavour the fragment holds is not authored: its controls pair as the merge branch pairs them.
    const bool psdHeld = countAcrossLods(psdAt, unitIdSpan) != 0u;
    const bool mlHeld = countAcrossLods(mlAt, unitIdSpan) != 0u;
    const bool rbfHeld = countAcrossLods(rbfAt, unitIdSpan) != 0u;
    if (!psdHeld && !storeFlavourNames(reader, psdIdx, fragment.psdControls(kGlobalChunk))) {
        return passRefused("rdfControlToDNA3", "assigning the PSD control ids");
    }
    if (!mlHeld && !storeFlavourNames(reader, mlIdx, fragment.mlControls(kGlobalChunk))) {
        return passRefused("rdfControlToDNA3", "assigning the ML control ids");
    }
    if (!rbfHeld && !storeFlavourNames(reader, rbfIdx, fragment.rbfControls(kGlobalChunk))) {
        return passRefused("rdfControlToDNA3", "assigning the RBF control ids");
    }

    // Import-as-merge: record RDF's per-flavour enumerations - of a flavour
    // authored here the ordinal order, its assignment order; of one the
    // fragment held the pairing.
    const auto guiControls = ordinalPids(asConst(fragment), dna3::objects::GUIControl, alloc);
    const auto rawControls = ordinalPids(asConst(fragment), dna3::objects::RawControl, alloc);
    recordFormatOrder(fragment, Format::RDF, dna3::objects::GUIControl, guiControls);
    recordFormatOrder(fragment, Format::RDF, dna3::objects::RawControl, rawControls);
    if (psdHeld) {
        if (!recordControlFormatNames(reader, fragment, psdAt, psdOf, psdIdx, dna3::objects::PSDControl, alloc)) {
            return passRefused("rdfControlToDNA3", "shaping a LOD's PSD control names");
        }
    } else {
        const auto psdControls = ordinalPids(asConst(fragment), dna3::objects::PSDControl, alloc);
        recordFormatOrder(fragment, Format::RDF, dna3::objects::PSDControl, psdControls);
    }
    if (mlHeld) {
        if (!recordControlFormatNames(reader, fragment, mlAt, mlOf, mlIdx, dna3::objects::MLControl, alloc)) {
            return passRefused("rdfControlToDNA3", "shaping a LOD's ML control names");
        }
    } else {
        const auto mlControls = ordinalPids(asConst(fragment), dna3::objects::MLControl, alloc);
        recordFormatOrder(fragment, Format::RDF, dna3::objects::MLControl, mlControls);
    }
    if (rbfHeld) {
        if (!recordControlFormatNames(reader, fragment, rbfAt, rbfOf, rbfIdx, dna3::objects::RBFControl, alloc)) {
            return passRefused("rdfControlToDNA3", "shaping a LOD's RBF control names");
        }
    } else {
        const auto rbfControls = ordinalPids(asConst(fragment), dna3::objects::RBFControl, alloc);
        recordFormatOrder(fragment, Format::RDF, dna3::objects::RBFControl, rbfControls);
    }

    // GUI-to-Raw: the one mapping at slot 0; the rdf u16 gui/raw indices
    // resolve to PIDs via the just-populated slot maps.
    const std::uint16_t numMaps = reader.getGUIToRawCount();
    if (numMaps > 0u) {
        if (!fragment.guis().ids().resize(1u)) {
            return passRefused("rdfControlToDNA3", "assigning the GUI-to-raw record's id");
        }

        const auto guiIds = asConst(fragment).guiControls(kGlobalChunk).ids();
        const auto rawIds = asConst(fragment).rawControls(kGlobalChunk).ids();
        auto stated = impl::makeVec<dna3::GUIToRawMapping>(alloc);
        stated.reserve(numMaps);
        impl::DroppedIndices swapped;
        for (std::uint16_t i = 0; i < numMaps; ++i) {
            const auto guiIdx = reader.getGUIToRawInputIndex(i);
            const auto rawOrdinal = reader.getGUIToRawOutputIndex(i);
            dna3::GUIToRawMapping row{};
            row.guiControlId = (guiIdx < guiIds.length()) ? guiIds[guiIdx] : n2io::PersistentId{};
            row.rawControlId = (rawOrdinal < rawIds.length()) ? rawIds[rawOrdinal] : n2io::PersistentId{};
            if (setBand(&row, reader.getGUIToRawFromValue(i), reader.getGUIToRawToValue(i))) {
                swapped.add(i);
            }
            row.slope = reader.getGUIToRawSlopeValue(i);
            row.cut = reader.getGUIToRawCutValue(i);
            stated.push_back(row);
        }
        auto cfg = impl::makeVec<n2io::PersistentId>(alloc);
        cfg.push_back(asConst(fragment).guis().ids()[0]);
        recordFormatOrder(fragment, Format::RDF, dna3::objects::GUI, cfg);
        if (!impl::stateGUIToRawEntries(fragment,
                                        cfg[0],
                                        stated,
                                        unnumberedObjects(asConst(fragment), Format::RDF, kGUIToRawControlTypes, alloc),
                                        alloc)) {
            return passRefused("rdfControlToDNA3", "authoring the GUI-to-raw record's entries");
        }
        reportBandsStatedReversed(report, "guiToRawMapping", swapped);
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

void rdfLODToDNA3(const rdf::LODReader& /*reader*/, dna3::Fragment& /*fragment*/) {
}

// RDF-global mesh index -> mesh PID. The RDF-recorded mesh list (written at
// assignment by rdfMeshToDNA3) IS the mapping - it binds each rdf-g to RDF's own
// row even when a merged-in DNA twin shares the name. Name resolution is the
// legacy fallback. Missing entry => null PID.
PidVec resolveMeshPidsByName(const rdf::RigDefinitionReader& reader,
                             const dna3::Fragment& fragment,
                             const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numMeshes = reader.getMeshCount();
    {
        auto recorded = impl::makeVec<n2io::PersistentId>(alloc);
        if (tryReadFormatOrder(fragment, Format::RDF, dna3::objects::Mesh, recorded) && recorded.size() == numMeshes) {
            return recorded;
        }
    }
    auto byName = impl::makeHashed<impl::Map<impl::String, n2io::PersistentId, impl::StringHash>>(alloc);
    const std::uint32_t kTotalLods = reader.getLODCount() + 1u;
    const ChunkLODs meshChunks{fragment, dna3::units::meshIdTable, alloc};
    for (std::uint32_t L = 0; L < kTotalLods; ++L) {
        const auto meshes = fragment.meshes(meshChunks.ownChunkOf(L));
        const auto ids = meshes.ids();
        const auto names = meshes.names();
        const auto n = std::min(ids.length(), names.length());
        for (std::uint32_t i = 0; i < n; ++i) {
            const auto nm = names[i];
            N2IO_IGNORE_USELESS_CAST_PUSH
            const auto name = impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
            N2IO_IGNORE_USELESS_CAST_POP
            byName.emplace(name, ids[i]);
        }
    }
    pma::Vector<n2io::PersistentId> out(numMeshes, n2io::PersistentId{}, alloc);
    for (std::uint16_t g = 0; g < numMeshes; ++g) {
        const auto nm = reader.getMeshName(g);
        const auto it = byName.find(impl::makeString(nm.data(), nm.size(), alloc));
        if (it != byName.end())
            out[g] = it->second;
    }
    return out;
}

namespace {

// The `numRecords` source records of one table, record g stored with the mesh
// `meshOf(g)`, grouped by the chunk that stores each (`meshChunk`, the
// meshes' chunks), source order kept within a chunk; `chunkOrdered` is
// whether reading the chunks in order gives the source order back - where
// it does not, the caller keeps the order with recordRecordOrder.
template<class MeshFn>
pma::Vector<pma::Vector<std::uint16_t>> recordsByChunk(std::uint16_t numRecords,
                                                       MeshFn meshOf,
                                                       const impl::PidIndexMap& meshChunk,
                                                       bool& chunkOrdered,
                                                       const pma::PolyAllocator<char>& alloc) {
    auto records = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);
    n2io::UnitId last = 0u;
    chunkOrdered = true;
    for (std::uint16_t g = 0; g < numRecords; ++g) {
        const n2io::UnitId chunk = entryChunk(meshChunk, meshOf(g));
        chunkOrdered = chunkOrdered && chunk >= last;
        last = chunk;
        if (records.size() <= chunk) {
            records.resize(static_cast<std::size_t>(chunk) + 1u);
        }
        records[chunk].push_back(g);
    }
    return records;
}

// RDF's order of the `numRecords` records of one table, record g stored with the
// mesh `meshOf(g)`, as the RDF `kind` entry.
template<class MeshFn>
void recordRecordOrder(dna3::Fragment& fragment,
                       n2io::ObjectType kind,
                       std::uint16_t numRecords,
                       MeshFn meshOf,
                       const pma::PolyAllocator<char>& alloc) {
    auto order = impl::makeVec<n2io::PersistentId>(alloc);
    order.reserve(numRecords);
    for (std::uint16_t g = 0; g < numRecords; ++g) {
        order.push_back(meshOf(g));
    }
    recordFormatOrder(fragment, Format::RDF, kind, order);
}

}  // namespace

bool rdfMeshToDNA3(const rdf::RigDefinitionReader& reader,
                   dna3::Fragment& fragment,
                   Report& report,
                   const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numLODs = reader.getLODCount();
    const std::uint16_t numMeshes = reader.getMeshCount();
    if (numMeshes == 0u) {
        // Recorded-empty is meaningful: this format enumerates no meshes.
        recordFormatOrder(fragment, Format::RDF, dna3::objects::Mesh, av::ConstArrayView<n2io::PersistentId>{});
        return true;
    }
    const std::uint16_t kNoLODChunk = numLODs;
    const std::uint32_t kTotalLods = numLODs + 1u;
    const dna3::Fragment& cfrag = fragment;
    const ChunkLODs meshChunks{cfrag, dna3::units::meshIdTable, alloc};
    if (!meshChunks.everyLODHasOwnChunk()) {
        return passRefused("rdfMeshToDNA3", "finding each LOD's own chunk for its meshes");
    }

    // A mesh is stored at the LOD listing it; one no LOD lists that a skin
    // transfer reads, with the mesh the first such transfer deforms.
    const auto meshSet =
        rdfListings(numLODs, numMeshes, [&reader](std::uint16_t lod) { return reader.getLODMeshIndices(lod); }, alloc);
    pma::Vector<std::int32_t> ownerLod(numMeshes, -1, alloc);
    for (std::uint16_t g = 0; g < numMeshes; ++g) {
        if (!meshSet[g].empty()) {
            ownerLod[g] = static_cast<std::int32_t>(meshSet[g].back());
        }
    }
    for (bool placed = true; placed;) {
        placed = false;
        for (std::uint16_t t = 0; t < reader.getSkinTransferCount(); ++t) {
            const std::uint16_t geometry = reader.getSkinTransferGeometryMeshIndex(t);
            if (geometry >= numMeshes || ownerLod[geometry] < 0) {
                continue;
            }
            const std::uint16_t sources[] = {reader.getSkinTransferTargetMeshIndex(t), reader.getSkinTransferSourceMeshIndex(t)};
            for (const std::uint16_t g : sources) {
                if (g < numMeshes && ownerLod[g] < 0) {
                    ownerLod[g] = ownerLod[geometry];
                    placed = true;
                }
            }
        }
    }
    for (std::uint16_t g = 0; g < numMeshes; ++g) {
        if (ownerLod[g] < 0)
            ownerLod[g] = static_cast<std::int32_t>(kNoLODChunk);
    }

    // Merge: a mesh the first importer authored is paired by name and must
    // agree on its topology and LOD listing; an RDF mesh exported to the rig
    // with no stored twin aborts, one not exported is RDF's own and is
    // assigned below. The RDF enumeration recorded at the end is BOTH the
    // rdf-g -> pid mapping and the RDF export's membership + numbering.
    pma::Vector<n2io::PersistentId> rdfMeshPids(numMeshes, n2io::PersistentId{}, alloc);
    pma::Vector<std::int32_t> pairedLod(numMeshes, -1, alloc);
    pma::Vector<std::uint32_t> pairedSlot(numMeshes, 0u, alloc);
    // RDF states no skin: a paired mesh's influence cap is judged and stored
    // beside the first importer's.
    pma::Vector<std::uint32_t> pairedWidestInfluenceSpan(numMeshes, 0u, alloc);
    if (countAcrossLods([&](std::uint32_t L) { return cfrag.meshes(L); }, chunkSpanOf(cfrag)) != 0u) {
        const auto byName =
            gatherNameToPidAcrossLods([&](std::uint32_t L) { return cfrag.meshes(L); }, chunkSpanOf(cfrag), alloc);
        const auto placementOf = objectSlots(cfrag, dna3::objects::Mesh, alloc);
        auto claimed = impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, std::uint8_t>>(alloc);
        for (std::uint16_t g = 0; g < numMeshes; ++g) {
            const auto nm = reader.getMeshName(g);
            const auto it = byName.find(impl::makeString(nm.data(), nm.size(), alloc));
            if (it == byName.end()) {
                if (!reader.getMeshExportedToRig(g)) {
                    continue;
                }
                std::fprintf(stderr,
                             "rdfMeshToDNA3: merge aborted - RDF mesh %u \"%.*s\" is exported to the rig but the "
                             "already-imported rig has no mesh of that name; the pair is not a lossless match\n",
                             g,
                             impl::printedLength<256>(nm.size()),
                             nm.data() != nullptr ? nm.data() : "");
                return false;
            }
            const auto placed = placementOf.find(it->second);
            if (placed == placementOf.end()) {
                std::fprintf(stderr,
                             "rdfMeshToDNA3: merge aborted - RDF mesh %u \"%.*s\" names a stored mesh no chunk places; the "
                             "pair is not a lossless match\n",
                             g,
                             impl::printedLength<256>(nm.size()),
                             nm.data() != nullptr ? nm.data() : "");
                return false;
            }
            const std::uint8_t present{1};
            if (!claimed.emplace(it->second, present).second) {
                std::fprintf(stderr,
                             "rdfMeshToDNA3: merge aborted - RDF mesh %u \"%.*s\" names a stored mesh another RDF mesh "
                             "already pairs with; the pair is not a lossless match\n",
                             g,
                             impl::printedLength<256>(nm.size()),
                             nm.data() != nullptr ? nm.data() : "");
                return false;
            }
            const std::uint32_t L = placed->second.unit;
            const auto slot = static_cast<std::uint32_t>(placed->second.slot);
            const MeshTopology incoming{reader.getMeshVertexCount(g),
                                        reader.getMeshUVCount(g),
                                        reader.getMeshFaceCount(g),
                                        reader.getMeshMaximumInfluencePerVertex(g),
                                        reader.getMeshBlendShapeChannelCount(g)};
            const auto meshes = cfrag.meshes(L);
            pairedWidestInfluenceSpan[g] = widestInfluenceSpanOf(cfrag, it->second);
            if (!pairedMeshAgrees("rdfMeshToDNA3",
                                  slot < meshes.names().length() ? meshes.names()[slot] : n2io::Buffer<const char>{},
                                  storedMeshTopology(cfrag, L, slot),
                                  incoming,
                                  pairedWidestInfluenceSpan[g],
                                  storedMeshListing(cfrag, L, numLODs, it->second, alloc),
                                  meshSet[g])) {
                return false;
            }
            if (!recordListing(fragment, Format::RDF, dna3::units::meshIdTable, L, numLODs, it->second, meshSet[g])) {
                std::fprintf(stderr,
                             "rdfMeshToDNA3: recording RDF's LOD listing of mesh %u as its LOD set refused; the import "
                             "refuses\n",
                             g);
                return false;
            }
            rdfMeshPids[g] = it->second;
            pairedLod[g] = static_cast<std::int32_t>(L);
            pairedSlot[g] = slot;
        }
        if (!everyStoredMeshClaimed("rdfMeshToDNA3", cfrag, Format::RDF, claimed, alloc)) {
            return false;
        }
        // The paired rows take RDF's definition columns (the RDF export reads
        // them); the geometry stays the first importer's.
        auto influenceCapsRaised = impl::makeString("", 0u, alloc);
        for (std::uint16_t g = 0; g < numMeshes; ++g) {
            if (pairedLod[g] < 0) {
                continue;
            }
            const auto L = static_cast<std::uint32_t>(pairedLod[g]);
            const std::uint32_t slot = pairedSlot[g];
            const n2io::LengthType rows = cfrag.meshes(L).ids().length();
            // Resize every column before binding views: a later resize can relocate an earlier one's payload.
            if (!fragment.meshes(L).flags().resize(rows) || !fragment.meshes(L).numVertices().resize(rows) ||
                !fragment.meshes(L).numUVs().resize(rows) || !fragment.meshes(L).numFaces().resize(rows) ||
                !fragment.meshes(L).maxInfluencesPerVertex().resize(rows)) {
                return passRefused("rdfMeshToDNA3", "shaping a paired mesh's definition columns");
            }
            {
                auto meshes = fragment.meshes(L);
                auto exp = meshes.flags();
                auto vc = meshes.numVertices();
                auto uc = meshes.numUVs();
                auto fc = meshes.numFaces();
                auto mi = meshes.maxInfluencesPerVertex();
                exp[slot] = reader.getMeshExportedToRig(g) ? dna3::objectFlags::Exported : 0u;
                vc[slot] = reader.getMeshVertexCount(g);
                uc[slot] = reader.getMeshUVCount(g);
                fc[slot] = reader.getMeshFaceCount(g);
                const std::uint32_t statedCap = reader.getMeshMaximumInfluencePerVertex(g);
                mi[slot] = storedInfluenceCap(statedCap, pairedWidestInfluenceSpan[g]);
                if (mi[slot] != statedCap) {
                    tallyMesh(influenceCapsRaised, g, statedCap, "to", mi[slot]);
                }
            }
            if (!recordNumRDFMeshBlendShapeChannels(fragment, rdfMeshPids[g], reader.getMeshBlendShapeChannelCount(g))) {
                std::fprintf(stderr,
                             "rdfMeshToDNA3: recording RDF's blend shape channel count of mesh %u refused; the import "
                             "refuses\n",
                             static_cast<unsigned>(g));
                return false;
            }
        }
        reportInfluenceCapsRaised(report, "RDF", influenceCapsRaised, alloc);
    }

    // (L, slot) -> rdf mesh index for the geometry pass below. Slots start after any
    // meshes already present (0 unless merging).
    auto lodSlotToRDF = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);
    lodSlotToRDF.resize(kTotalLods);
    auto lodSlotIndex = impl::makeVec<pma::Vector<n2io::LengthType>>(alloc);
    lodSlotIndex.resize(kTotalLods);
    pma::Vector<n2io::LengthType> perLodLen(kTotalLods, 0, alloc);
    for (std::uint32_t L = 0; L < kTotalLods; ++L) {
        perLodLen[L] = cfrag.meshes(meshChunks.ownChunkOf(L)).ids().length();
    }

    for (std::uint16_t g = 0; g < numMeshes; ++g) {
        if (pairedLod[g] >= 0) {
            continue;
        }
        const auto nm = reader.getMeshName(g);
        const auto L = static_cast<std::uint16_t>(ownerLod[g]);
        const n2io::LengthType slot = perLodLen[L];
        {
            auto meshes = fragment.meshes(meshChunks.ownChunkOf(L));
            auto ids = meshes.ids();
            auto names = meshes.names();
            auto exp = meshes.flags();
            auto vc = meshes.numVertices();
            auto uc = meshes.numUVs();
            auto fc = meshes.numFaces();
            auto mi = meshes.maxInfluencesPerVertex();
            if (!ids.resize(slot + 1u) || !names.resize(slot + 1u) || !exp.resize(slot + 1u) || !vc.resize(slot + 1u) ||
                !uc.resize(slot + 1u) || !fc.resize(slot + 1u) || !mi.resize(slot + 1u)) {
                return passRefused("rdfMeshToDNA3", "assigning a mesh's id");
            }
            // The name resize can move the byte store, never the unit's header:
            // the column handles bound above stay valid across it.
            if (!writeStringToBuffer(names[slot], nm.data(), nm.size())) {
                return passRefused("rdfMeshToDNA3", "authoring a mesh's name");
            }
            exp[slot] = reader.getMeshExportedToRig(g) ? dna3::objectFlags::Exported : 0u;
            vc[slot] = reader.getMeshVertexCount(g);
            uc[slot] = reader.getMeshUVCount(g);
            fc[slot] = reader.getMeshFaceCount(g);
            mi[slot] = reader.getMeshMaximumInfluencePerVertex(g);
        }
        rdfMeshPids[g] = cfrag.meshes(meshChunks.ownChunkOf(L)).ids()[slot];
        if (!recordNumRDFMeshBlendShapeChannels(fragment, rdfMeshPids[g], reader.getMeshBlendShapeChannelCount(g))) {
            std::fprintf(stderr,
                         "rdfMeshToDNA3: recording RDF's blend shape channel count of mesh %u refused; the import "
                         "refuses\n",
                         static_cast<unsigned>(g));
            return false;
        }
        perLodLen[L] = slot + 1u;
        lodSlotToRDF[L].push_back(g);
        lodSlotIndex[L].push_back(slot);
    }
    for (std::uint32_t L = 0; L < kTotalLods; ++L) {
        const auto& assigned = lodSlotToRDF[L];
        for (std::size_t k = 0; k < assigned.size(); ++k) {
            if (!recordListing(fragment,
                               Format::RDF,
                               dna3::units::meshIdTable,
                               meshChunks.ownChunkOf(L),
                               numLODs,
                               rdfMeshPids[assigned[k]],
                               meshSet[assigned[k]])) {
                std::fprintf(stderr,
                             "rdfMeshToDNA3: recording RDF's LOD listing of mesh %u as its LOD set refused; the import "
                             "refuses\n",
                             static_cast<unsigned>(assigned[k]));
                return false;
            }
        }
    }
    recordFormatOrder(fragment, Format::RDF, dna3::objects::Mesh, rdfMeshPids);

    // Geometry topology: RDF is definition-only, so populate only `faceVertexLayoutIndices`
    // (positions/UVs/vertexLayouts stay empty). RDF vertex indices are stored directly as
    // layout indices; export emits them raw when `vertexLayouts` is empty. Only meshes
    // assigned above are touched; paired meshes keep the first importer's geometry.
    for (std::uint32_t L = 0; L < kTotalLods; ++L) {
        const auto& rdfOfSlot = lodSlotToRDF[L];
        const std::uint16_t numSlots = static_cast<std::uint16_t>(rdfOfSlot.size());
        if (numSlots == 0u)
            continue;
        pma::Vector<n2io::PersistentId> slotPid(numSlots, n2io::PersistentId{}, alloc);
        {
            const auto ids = fragment.meshes(meshChunks.ownChunkOf(L)).ids();
            for (std::uint16_t s = 0; s < numSlots; ++s) {
                const n2io::LengthType absSlot = lodSlotIndex[L][s];
                if (absSlot < ids.length())
                    slotPid[s] = ids[absSlot];
            }
        }
        if (!fragment.meshGeometries(meshChunks.ownChunkOf(L)).geometries().resize(perLodLen[L])) {
            return passRefused("rdfMeshToDNA3", "shaping a LOD's mesh geometries");
        }
        for (std::uint16_t s = 0; s < numSlots; ++s) {
            const std::uint16_t g = rdfOfSlot[s];
            const n2io::LengthType absSlot = lodSlotIndex[L][s];
            const std::uint32_t numFaces = reader.getMeshFaceCount(g);

            // Size the flat pool + per-face (offset, length) columns once each; per-face nested resize is O(faces^2) in
            // cross-unit shifts.
            std::uint64_t totalFaceIndices = 0;
            for (std::uint32_t f = 0; f < numFaces; ++f)
                totalFaceIndices += reader.getMeshFaceVertexIndices(g, f).size();
            if (!poolOffsetWidthGate({"rdfMeshToDNA3", "faces", "mesh", "vertex indices", "a face offset"},
                                     g,
                                     totalFaceIndices)) {
                return false;
            }

            auto row = fragment.meshGeometries(meshChunks.ownChunkOf(L)).geometries()[absSlot];
            row.meshId() = slotPid[s];
            auto faceOffsets = row.faceOffsets();
            auto faceLengths = row.faceLengths();
            auto faceIndices = row.faceVertexLayoutIndices();
            if (!faceOffsets.resize(static_cast<n2io::LengthType>(numFaces)) ||
                !faceLengths.resize(static_cast<n2io::LengthType>(numFaces)) ||
                !faceIndices.resize(static_cast<n2io::LengthType>(totalFaceIndices))) {
                return passRefused("rdfMeshToDNA3", "shaping a mesh's faces");
            }

            // data() of the three lists is held across the loop - nothing from
            // their judged resizes to its end resizes a handle: the measured
            // exception to n2io's rule against caching it.
            auto* const offsets = faceOffsets.data();
            auto* const lengths = faceLengths.data();
            auto* const indices = faceIndices.data();
            std::uint32_t faceCursor = 0;
            for (std::uint32_t f = 0; f < numFaces; ++f) {
                const auto fi = reader.getMeshFaceVertexIndices(g, f);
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
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

namespace {

// One part per RDF record of `kind`: a root (null parent, unpaired, side
// NoSymmetry written - the fresh cell reads Invalid - no type, no
// vocabulary) named verbatim, in RDF order, plus one Joint member entry of
// the record's name-resolved joints in RDF index order, an unresolved joint
// index a null placeholder; the parts are then recorded as the kind's RDF
// entry (a refused record - no attached extension - leaves them authored
// and unlisted; every entry point attaches one).
template<class NameFn, class JointsFn>
bool rdfPartsToDNA3(dna3::Fragment& fragment,
                    const RDFPartKind& kind,
                    std::uint16_t length,
                    NameFn&& nameAt,
                    JointsFn&& jointsAt,
                    const PidVec& jointPidByGlobal,
                    const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    // Resize every column before binding views: a later resize can relocate an earlier one's payload.
    auto parts = fragment.parts();
    const n2io::LengthType base = parts.ids().length();
    const n2io::LengthType total = base + static_cast<n2io::LengthType>(length);
    if (!parts.ids().resize(total) || !parts.names().resize(total) || !parts.partTypeIds().resize(total) ||
        !parts.parentIds().resize(total) || !parts.mirrorIds().resize(total) || !parts.sides().resize(total) ||
        !parts.vocabularyIds().resize(total)) {
        return passRefused("rdfPartsToDNA3", "assigning the part ids");
    }
    {
        auto sides = parts.sides();
        for (std::uint16_t g = 0; g < length; ++g) {
            sides[base + static_cast<n2io::LengthType>(g)] = dna3::SymmetrySide::NoSymmetry;
        }
    }
    // A string row's resize moves its column's payload: the row handles are
    // acquired per row, after the sides pass.
    for (std::uint16_t g = 0; g < length; ++g) {
        const n2io::LengthType slot = base + static_cast<n2io::LengthType>(g);
        const auto nm = nameAt(g);
        if (!writeStringToBuffer(parts.names()[slot], nm.data(), nm.size())) {
            return passRefused("rdfPartsToDNA3", "authoring a part's name");
        }
    }

    // Snapshot the part ids: the member unit is created and grown next.
    auto partPids = impl::makeVec<n2io::PersistentId>(alloc);
    partPids.reserve(length);
    {
        const auto ids = parts.ids();
        for (std::uint16_t g = 0; g < length; ++g)
            partPids.push_back(ids[base + static_cast<n2io::LengthType>(g)]);
    }

    auto members = fragment.partMembers();
    const n2io::LengthType entryBase = members.partIds().length();
    const n2io::LengthType entryTotal = entryBase + static_cast<n2io::LengthType>(length);
    if (!members.partIds().resize(entryTotal) || !members.objectTypes().resize(entryTotal) ||
        !members.memberIds().resize(entryTotal)) {
        return passRefused("rdfPartsToDNA3", "shaping the parts' member entries");
    }
    // A member list's resize moves the unit's payloads: the handles are
    // acquired per entry.
    for (std::uint16_t g = 0; g < length; ++g) {
        const n2io::LengthType entry = entryBase + static_cast<n2io::LengthType>(g);
        members.partIds()[entry] = partPids[g];
        members.objectTypes()[entry] = dna3::objects::Joint;
        const auto ji = jointsAt(g);
        auto mb = members.memberIds()[entry];
        if (!mb.resize(static_cast<n2io::LengthType>(ji.size()))) {
            return passRefused("rdfPartsToDNA3", "shaping a part's member list");
        }
        for (std::size_t k = 0; k < ji.size(); ++k) {
            const std::uint16_t jg = ji[k];
            mb[static_cast<std::uint32_t>(k)] = jg < jointPidByGlobal.size() ? jointPidByGlobal[jg] : n2io::PersistentId{};
        }
    }
    recordFormatOrder(fragment, Format::RDF, kind.kind, partPids);
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

// Lists `membersOf(g)` - ids of `objectType`, in order - on the g-th part
// of `partPids`: a part listing any member gets an entry appended. A null
// slot of `partPids` names no part and lists nothing.
template<class MembersFn>
bool listOnParts(dna3::Fragment& fragment,
                 const PidVec& partPids,
                 n2io::ObjectType objectType,
                 MembersFn&& membersOf,
                 const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const n2io::LengthType kNoEntry = std::numeric_limits<n2io::LengthType>::max();
    pma::Vector<n2io::LengthType> entryOf(partPids.size(), kNoEntry, alloc);
    n2io::LengthType total = asConst(fragment).partMembers().partIds().length();
    for (std::size_t g = 0; g < partPids.size(); ++g) {
        if (!(partPids[g] == n2io::PersistentId{}) && !membersOf(g).empty()) {
            entryOf[g] = total++;
        }
    }
    if (total == 0u) {
        return true;
    }
    // Sized whatever the entry count: a loaded unit may hold a dependent
    // column shorter than its anchor.
    auto members = fragment.partMembers();
    if (!members.partIds().resize(total) || !members.objectTypes().resize(total) || !members.memberIds().resize(total)) {
        return passRefused("listOnParts", "shaping the parts' member entries");
    }
    // A member list's resize moves the unit's payloads: the handles are
    // acquired per entry.
    for (std::size_t g = 0; g < partPids.size(); ++g) {
        const n2io::LengthType entry = entryOf[g];
        if (entry == kNoEntry) {
            continue;
        }
        const auto& ids = membersOf(g);
        members.partIds()[entry] = partPids[g];
        members.objectTypes()[entry] = objectType;
        auto list = members.memberIds()[entry];
        if (!list.resize(static_cast<n2io::LengthType>(ids.size()))) {
            return passRefused("listOnParts", "shaping a part's member list");
        }
        for (std::size_t k = 0; k < ids.size(); ++k) {
            list[static_cast<n2io::LengthType>(k)] = ids[k];
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

}  // namespace

bool rdfRegionToDNA3(const rdf::RigDefinitionReader& reader, dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numRegions = reader.getRegionCount();
    if (numRegions == 0u)
        return true;

    const auto jointPidByGlobal = resolveExistingPids(
        asConst(fragment),
        Format::RDF,
        dna3::objects::Joint,
        [&](std::uint32_t L) { return asConst(fragment).joints(L); },
        reader.getJointCount(),
        [&](std::uint16_t i) { return reader.getJointName(i); },
        alloc);

    return rdfPartsToDNA3(
        fragment,
        kRegionKind,
        numRegions,
        [&](std::uint16_t g) { return reader.getRegionName(g); },
        [&](std::uint16_t g) { return reader.getRegionJointIndices(g); },
        jointPidByGlobal,
        alloc);
}

bool rdfSplitJointsToDNA3(const rdf::RigDefinitionReader& reader,
                          dna3::Fragment& fragment,
                          const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numSplitJoints = reader.getSplitJointsCount();
    if (numSplitJoints == 0u)
        return true;

    const auto jgPidByGlobal = readFormatOrder(asConst(fragment), Format::RDF, kJointGroupKind.kind, alloc);

    pma::Vector<PidVec> splitJointsOfGroup(jgPidByGlobal.size(), impl::makeVec<n2io::PersistentId>(alloc), alloc);
    {
        auto sj = fragment.splitJoints();
        if (!sj.ids().resize(numSplitJoints) || !sj.multipliers().resize(numSplitJoints) ||
            !sj.rotations().resize(numSplitJoints) || !sj.rotationAttributes().resize(numSplitJoints)) {
            return passRefused("rdfSplitJointsToDNA3", "assigning the split joint ids");
        }
        const auto ids = sj.ids();
        auto multipliers = sj.multipliers();
        auto rotations = sj.rotations();
        auto rotationAttributes = sj.rotationAttributes();
        for (std::uint16_t g = 0; g < numSplitJoints; ++g) {
            const std::uint16_t jg = reader.getSplitJointsJointGroupIndex(g);
            const auto rot = reader.getSplitJointsRotation(g);
            multipliers[g] = reader.getSplitJointsMultiplier(g);
            rotations[g] = tdm::fvec4{rot.x, rot.y, rot.z, 0.0f};
            rotationAttributes[g] = rotationTags(false);
            if (jg < splitJointsOfGroup.size()) {
                splitJointsOfGroup[jg].push_back(ids[g]);
            }
        }
        // RDF SplitJoints have no names - leave the names column empty.
    }
    return listOnParts(
        fragment,
        jgPidByGlobal,
        kJointGroupKind.listed,
        [&splitJointsOfGroup](std::size_t g) -> const PidVec& { return splitJointsOfGroup[g]; },
        alloc);
}

bool rdfSplitMapToDNA3(const rdf::RigDefinitionReader& reader,
                       dna3::Fragment& fragment,
                       Report& report,
                       const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numSplitMaps = reader.getSplitMapCount();
    if (numSplitMaps == 0u)
        return true;

    const auto meshPidByGlobal = resolveMeshPidsByName(reader, fragment, alloc);
    const auto meshChunk = objectChunks(asConst(fragment), dna3::objects::Mesh, alloc);

    // Identity table + names first (independent unit).
    {
        auto smid = fragment.splitMaps();
        auto smIds = smid.ids();
        auto smNames = smid.names();
        if (!smIds.resize(numSplitMaps) || !smNames.resize(numSplitMaps)) {
            return passRefused("rdfSplitMapToDNA3", "assigning the split map ids");
        }
        for (std::uint16_t g = 0; g < numSplitMaps; ++g) {
            const auto nm = reader.getSplitMapName(g);
            if (!writeStringToBuffer(smNames[g], nm.data(), nm.size())) {
                return passRefused("rdfSplitMapToDNA3", "authoring a split map's name");
            }
        }
    }

    // Snapshot identity PIDs before touching SplitMapMasks - a mask-unit resize can realloc the identity buffer.
    auto smPids = impl::makeVec<n2io::PersistentId>(alloc);
    smPids.reserve(numSplitMaps);
    {
        const auto smIds = fragment.splitMaps().ids();
        for (std::uint16_t g = 0; g < numSplitMaps; ++g)
            smPids.push_back(smIds[g]);
    }

    // One mask entry per splitmap (RDF is one-mesh-per-splitmap), appended
    // in RDF order, one resize per chunk. Refetch the proxy each entry -
    // weights.resize reallocates the parent unit, invalidating captured
    // proxies.
    pma::Vector<n2io::PersistentId> maskMesh(numSplitMaps, n2io::PersistentId{}, alloc);
    pma::Vector<n2io::UnitId> maskChunk(numSplitMaps, 0u, alloc);
    std::uint32_t chunkSpan = 1u;
    auto pastMeshes = impl::makeString("", 0u, alloc);
    for (std::uint16_t g = 0; g < numSplitMaps; ++g) {
        const std::uint16_t mg = reader.getSplitMapMeshIndex(g);
        const bool listed = mg < meshPidByGlobal.size();
        maskMesh[g] = listed ? meshPidByGlobal[mg] : n2io::PersistentId{};
        if (!listed) {
            char mask[64];
            std::snprintf(mask,
                          sizeof(mask),
                          "%ssplit map %u mesh %u",
                          pastMeshes.empty() ? "" : ", ",
                          static_cast<unsigned>(g),
                          static_cast<unsigned>(mg));
            pastMeshes.append(mask);
        }
        maskChunk[g] = entryChunk(meshChunk, maskMesh[g]);
        chunkSpan = chunkSpan > maskChunk[g] + 1u ? chunkSpan : maskChunk[g] + 1u;
    }
    pma::Vector<n2io::LengthType> entryOf(chunkSpan, 0u, alloc);
    for (std::uint16_t g = 0; g < numSplitMaps; ++g)
        ++entryOf[maskChunk[g]];
    for (std::uint32_t chunk = 0; chunk < chunkSpan; ++chunk) {
        if (entryOf[chunk] == 0u)
            continue;
        const auto base = asConst(fragment).splitMapMasks(chunk).masks().length();
        if (!fragment.splitMapMasks(chunk).masks().resize(base + entryOf[chunk])) {
            return passRefused("rdfSplitMapToDNA3", "shaping a chunk's split map masks");
        }
        entryOf[chunk] = base;
    }
    // A mask is copied as the RDF states it, one weight per vertex or not.
    auto sizedApart = impl::makeString("", 0u, alloc);
    for (std::uint16_t g = 0; g < numSplitMaps; ++g) {
        const auto chunk = maskChunk[g];
        auto p = fragment.splitMapMasks(chunk).masks()[entryOf[chunk]++];
        p.splitMapId() = smPids[g];
        p.meshId() = maskMesh[g];
        const auto w = reader.getSplitMapWeights(g);
        auto wb = p.weights();
        if (!wb.resize(static_cast<n2io::LengthType>(w.size()))) {
            return passRefused("rdfSplitMapToDNA3", "shaping a split map mask's weights");
        }
        if (w.size() != 0u) {
            std::memcpy(wb.data(), w.data(), w.size() * sizeof(*w.data()));
        }
        const std::uint16_t mesh = reader.getSplitMapMeshIndex(g);
        if (mesh < reader.getMeshCount() && w.size() != reader.getMeshVertexCount(mesh)) {
            char mask[96];
            std::snprintf(mask,
                          sizeof(mask),
                          "%ssplit map %u %zu of %u",
                          sizedApart.empty() ? "" : ", ",
                          static_cast<unsigned>(g),
                          w.size(),
                          static_cast<unsigned>(reader.getMeshVertexCount(mesh)));
            sizedApart.append(mask);
        }
    }
    if (!sizedApart.empty()) {
        auto note = impl::makeString("", 0u, alloc);
        note.append("splitMaps: malformed RDF - masks whose weights are not one per vertex of their mesh, weights of "
                    "vertices: ");
        note.append(sizedApart);
        note.append("; kept as stated - dna3algo::validate's SplitMapMaskColumnLength");
        addNote(report, Report::Code::SplitMapMaskSizedApartFromMesh, note);
    }
    if (!pastMeshes.empty()) {
        char head[128];
        std::snprintf(head,
                      sizeof(head),
                      "splitMaps: malformed RDF - masks whose mesh index is past the RDF's %zu meshes: ",
                      meshPidByGlobal.size());
        auto note = impl::makeString(head, std::strlen(head), alloc);
        note.append(pastMeshes);
        note.append("; each mesh index dropped, its mask kept with no mesh");
        addNote(report, Report::Code::SplitMapMasksPastMeshes, note);
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool rdfJointGroupToDNA3(const rdf::RigDefinitionReader& reader,
                         dna3::Fragment& fragment,
                         const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numJointGroups = reader.getJointGroupCount();
    if (numJointGroups == 0u)
        return true;

    const auto jointPidByGlobal = resolveExistingPids(
        asConst(fragment),
        Format::RDF,
        dna3::objects::Joint,
        [&](std::uint32_t L) { return asConst(fragment).joints(L); },
        reader.getJointCount(),
        [&](std::uint16_t i) { return reader.getJointName(i); },
        alloc);

    return rdfPartsToDNA3(
        fragment,
        kJointGroupKind,
        numJointGroups,
        [&](std::uint16_t g) { return reader.getJointGroupName(g); },
        [&](std::uint16_t g) { return reader.getJointGroupJointIndices(g); },
        jointPidByGlobal,
        alloc);
}

namespace {

// Calls `fn` with the RDF index of each operand the function row of record
// `x` names, in row order.
template<class TFn>
void forEachOperand(const rdf::RigDefinitionReader& reader, std::uint16_t x, TFn fn) {
    const std::uint16_t fi = reader.getExpressionFunctionIndex(x);
    switch (reader.getExpressionFunctionType(x)) {
    case rdf::ExpressionFunctionType::Split:
        fn(reader.getSplitExpressionFunctionSourceExpressionIndex(fi));
        break;
    case rdf::ExpressionFunctionType::Subtract:
        fn(reader.getSubtractExpressionFunctionMinuendExpressionIndex(fi));
        fn(reader.getSubtractExpressionFunctionSubtrahendExpressionIndex(fi));
        break;
    case rdf::ExpressionFunctionType::Sum: {
        const auto ei = reader.getSumExpressionFunctionExpressionIndices(fi);
        const std::size_t paired = pairsBothListsState(ei.size(), reader.getSumExpressionFunctionMultipliers(fi).size());
        for (std::size_t j = 0; j < paired; ++j) {
            fn(ei[j]);
        }
        break;
    }
    case rdf::ExpressionFunctionType::NoOperation:
    case rdf::ExpressionFunctionType::Phase:
    case rdf::ExpressionFunctionType::Unspecified:
    default:
        break;
    }
}

// The RDF expression records of one import (rdfExpressionToDNA3's
// contract) mapped onto DNA3's expressions and phases: phases are assigned
// expression-major, so slot = base[g] + k; a phase past those an
// expression's records spell has no record.
// Constructed before the phase ids exist it holds the record tables alone;
// the phase columns are snapshot once, as later variable-size column writes
// relocate the unit.
class PhaseImport {
public:
    PhaseImport(const rdf::RigDefinitionReader& reader, const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) :
        expressionOf_{impl::makeVec<std::uint16_t>(alloc)},
        phaseOf_{impl::makeVec<std::uint16_t>(alloc)},
        indexOfExpression_{impl::makeVec<std::uint16_t>(alloc)},
        recordOf_{impl::makeVec<std::uint16_t>(alloc)},
        base_{impl::makeVec<std::uint32_t>(alloc)},
        pids_{gatherSingletonPids([&]() { return fragment.expressionPhases(); }, alloc)},
        driving_{impl::makeVec<n2io::PersistentId>(alloc)} {
        const std::uint16_t numExpressions = reader.getExpressionCount();
        const std::uint16_t phaseRows = reader.getPhaseExpressionFunctionCount();
        expressionOf_.assign(numExpressions, kNoExpression);
        phaseOf_.assign(numExpressions, 0u);
        auto source = impl::makeVec<std::uint16_t>(alloc);
        source.assign(numExpressions, kNoExpression);
        for (std::uint16_t x = 0; x < numExpressions; ++x) {
            if (reader.getExpressionFunctionType(x) != rdf::ExpressionFunctionType::Phase) {
                continue;
            }
            const std::uint16_t row = reader.getExpressionFunctionIndex(x);
            if (row >= phaseRows) {
                continue;
            }
            const std::uint16_t main = reader.getPhaseExpressionFunctionSourceExpressionIndex(row);
            if (main < numExpressions && main != x &&
                reader.getExpressionFunctionType(main) != rdf::ExpressionFunctionType::Phase) {
                source[x] = main;
                phaseOf_[x] = reader.getPhaseExpressionFunctionSourceExpressionPhase(row);
            }
        }
        for (std::uint16_t x = 0; x < numExpressions; ++x) {
            if (source[x] == kNoExpression) {
                expressionOf_[x] = static_cast<std::uint16_t>(indexOfExpression_.size());
                indexOfExpression_.push_back(x);
            }
        }
        const std::size_t n = indexOfExpression_.size();
        // Phase records of one expression take the positions of their phase
        // numbers in ascending order, ties in record order.
        auto phaseRecords = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);
        phaseRecords.resize(n, impl::makeVec<std::uint16_t>(alloc));
        for (std::uint16_t x = 0; x < numExpressions; ++x) {
            if (source[x] != kNoExpression) {
                phaseRecords[expressionOf_[source[x]]].push_back(x);
            }
        }
        auto numPhases = impl::makeVec<std::uint16_t>(alloc);
        numPhases.resize(n);
        for (std::size_t g = 0; g < n; ++g) {
            auto& records = phaseRecords[g];
            std::stable_sort(records.begin(), records.end(), [this](std::uint16_t l, std::uint16_t r) {
                return phaseOf_[l] < phaseOf_[r];
            });
            if (records.empty()) {
                records.push_back(indexOfExpression_[g]);
            }
            for (std::size_t k = 0; k < records.size(); ++k) {
                expressionOf_[records[k]] = static_cast<std::uint16_t>(g);
                phaseOf_[records[k]] = static_cast<std::uint16_t>(k);
            }
            numPhases[g] = static_cast<std::uint16_t>(records.size());
        }
        holdNamedPhases(reader, numPhases);
        base_.assign(n + 1u, 0u);
        for (std::size_t g = 0; g < n; ++g) {
            const auto& records = phaseRecords[g];
            recordOf_.insert(recordOf_.end(), records.begin(), records.end());
            recordOf_.resize(recordOf_.size() + (numPhases[g] - records.size()), kNoExpression);
            base_[g + 1u] = base_[g] + numPhases[g];
        }
        const auto driving = fragment.expressionPhases().drivingControlIds();
        driving_.assign(driving.begin(), driving.end());
    }

    std::uint16_t numExpressions() const {
        return static_cast<std::uint16_t>(indexOfExpression_.size());
    }

    // The record expression `g` is read from.
    std::uint16_t indexOfExpression(std::uint16_t g) const {
        return indexOfExpression_[g];
    }

    std::uint16_t phases(std::uint16_t g) const {
        return static_cast<std::uint16_t>(base_[static_cast<std::size_t>(g) + 1u] - base_[g]);
    }

    // The record phase `k` of expression `g` is read from: the phase record
    // that spells it, the expression's own for phase 0 of an expression
    // spelling none, kNoExpression for a phase only an operand names.
    std::uint16_t recordOf(std::uint16_t g, std::uint16_t k) const {
        return recordOf_[slot(g, k)];
    }

    // The leading phases of expression `g` a record spells.
    std::uint16_t numSpelledPhases(std::uint16_t g) const {
        std::uint16_t k = 0;
        while (k < phases(g) && recordOf(g, k) != kNoExpression) {
            ++k;
        }
        return k;
    }

    bool isPhaseRecord(std::uint16_t x) const {
        return x < expressionOf_.size() && indexOfExpression_[expressionOf_[x]] != x;
    }

    std::uint32_t length() const {
        return base_.back();
    }

    std::uint32_t slot(std::uint16_t g, std::uint16_t k) const {
        if (static_cast<std::size_t>(g) + 1u >= base_.size())
            return kNoPhaseSlot;
        const std::uint32_t s = base_[g] + k;
        return s < base_[static_cast<std::size_t>(g) + 1u] ? s : kNoPhaseSlot;
    }

    // The phase an RDF expression index names: a phase record its phase, a
    // main its first.
    std::uint32_t slot(std::uint16_t x) const {
        return x < expressionOf_.size() ? slot(expressionOf_[x], phaseOf_[x]) : kNoPhaseSlot;
    }

    std::uint16_t expressionOf(std::uint16_t x) const {
        return x < expressionOf_.size() ? expressionOf_[x] : kNoExpression;
    }

    std::uint16_t phaseOf(std::uint16_t x) const {
        return x < expressionOf_.size() ? phaseOf_[x] : std::uint16_t{0};
    }

    n2io::PersistentId pid(std::uint16_t g, std::uint16_t k) const {
        const std::uint32_t s = slot(g, k);
        return s < pids_.size() ? pids_[s] : n2io::PersistentId{};
    }

    n2io::PersistentId pid(std::uint16_t x) const {
        const std::uint32_t s = slot(x);
        return s < pids_.size() ? pids_[s] : n2io::PersistentId{};
    }

    // The phase an operand of phase `k`'s function row names: a phase record
    // its own phase, a main holding one phase that phase at every `k`, any
    // other main its phase `k` - the null id where it holds none.
    n2io::PersistentId operandPid(std::uint16_t x, std::uint16_t k) const {
        if (x >= expressionOf_.size()) {
            return n2io::PersistentId{};
        }
        if (isPhaseRecord(x)) {
            return pid(x);
        }
        const std::uint16_t g = expressionOf_[x];
        return pid(g, phases(g) == 1u ? std::uint16_t{0} : k);
    }

    // The control driving a phase - control-space consumers (PSD net inputs,
    // RBF pose outputs) resolve RDF's expression refs through it.
    n2io::PersistentId drivingControl(std::uint16_t x) const {
        const std::uint32_t s = slot(x);
        return s < driving_.size() ? driving_[s] : n2io::PersistentId{};
    }

private:
    // Grows `numPhases` to a fixed point: an operand main declaring more than
    // one phase holds each phase up to its declared count that a phase of
    // the expression naming it reads at its own number. A main declaring one
    // phase is read at it by every phase, and needs no more.
    void holdNamedPhases(const rdf::RigDefinitionReader& reader, pma::Vector<std::uint16_t>& numPhases) const {
        bool grown = true;
        while (grown) {
            grown = false;
            for (std::size_t g = 0; g < numPhases.size(); ++g) {
                grown = growOperandsOf(reader, g, numPhases) || grown;
            }
        }
    }

    // True when an operand main of expression `g` grew.
    bool growOperandsOf(const rdf::RigDefinitionReader& reader, std::size_t g, pma::Vector<std::uint16_t>& numPhases) const {
        const std::uint16_t asked = numPhases[g];
        bool grown = false;
        if (asked <= 1u) {
            return grown;
        }
        forEachOperand(reader, indexOfExpression_[g], [&](std::uint16_t x) {
            if (x >= expressionOf_.size() || isPhaseRecord(x)) {
                return;
            }
            const std::uint16_t held = std::min(asked, reader.getExpressionPhaseCount(x));
            std::uint16_t& holds = numPhases[expressionOf_[x]];
            if (held > holds) {
                holds = held;
                grown = true;
            }
        });
        return grown;
    }

    pma::Vector<std::uint16_t> expressionOf_;
    pma::Vector<std::uint16_t> phaseOf_;
    pma::Vector<std::uint16_t> indexOfExpression_;
    pma::Vector<std::uint16_t> recordOf_;
    pma::Vector<std::uint32_t> base_;
    pma::Vector<n2io::PersistentId> pids_;
    pma::Vector<n2io::PersistentId> driving_;
};

// Operand `operand` of the function of phase `phase` of expression
// `expression`.
struct OperandRead {
    std::uint16_t operand;
    std::uint16_t expression;
    std::uint16_t phase;
};

// The phase `read` names; an operand main holding no phase at its number
// leaves the input null, one entry naming it.
n2io::PersistentId readOperand(const PhaseImport& phaseRef, const OperandRead& read, Report& report) {
    const n2io::PersistentId pid = phaseRef.operandPid(read.operand, read.phase);
    const std::uint16_t source = phaseRef.expressionOf(read.operand);
    if (pid == n2io::PersistentId{} && source != kNoExpression) {
        char note[192];
        std::snprintf(note,
                      sizeof(note),
                      "expression %u phase %u: its function reads expression %u at phase %u, which it does not hold "
                      "(%u phases); the input is stored null",
                      static_cast<unsigned>(phaseRef.indexOfExpression(read.expression)),
                      static_cast<unsigned>(read.phase),
                      static_cast<unsigned>(read.operand),
                      static_cast<unsigned>(read.phase),
                      static_cast<unsigned>(phaseRef.phases(source)));
        addNote(report, Report::Code::ExpressionPhaseOperandUnheld, note);
    }
    return pid;
}

// The owner lists and function columns of every phase, the phase table
// sized and its ids and scalar columns written (rdfExpressionToDNA3).
bool rdfExpressionPhasesToDNA3(const rdf::RigDefinitionReader& reader,
                               dna3::Fragment& fragment,
                               Report& report,
                               const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    // Snapshot cross-ref PIDs before touching the operand list columns: a
    // list's resize reallocates the unit; refetch the list before every write.
    const PhaseImport phaseRef{reader, asConst(fragment), alloc};
    const std::uint16_t numExpressions = phaseRef.numExpressions();
    for (std::uint16_t g = 0; g < numExpressions; ++g) {
        const std::uint16_t x = phaseRef.indexOfExpression(g);
        const std::uint16_t phases = phaseRef.phases(g);
        const std::uint16_t declared = reader.getExpressionPhaseCount(x);
        char note[224];
        if (declared != 0u && declared != phases) {
            std::snprintf(note,
                          sizeof(note),
                          "expression %u: declares %u phases and holds %u; those are stored",
                          static_cast<unsigned>(x),
                          static_cast<unsigned>(declared),
                          static_cast<unsigned>(phases));
            addNote(report, Report::Code::ExpressionPhaseLengthDeclaredOtherwise, note);
        }
        if (reader.getExpressionFunctionType(x) == rdf::ExpressionFunctionType::Sum) {
            const std::uint16_t fi = reader.getExpressionFunctionIndex(x);
            pairsBothListsState("expression",
                                x,
                                "Sum expressions",
                                reader.getSumExpressionFunctionExpressionIndices(fi).size(),
                                "Sum multipliers",
                                reader.getSumExpressionFunctionMultipliers(fi).size(),
                                Report::Code::ParallelColumnsSizedApart,
                                report);
        }
        if (phaseRef.recordOf(g, 0u) == x) {
            continue;
        }
        if (reader.getExpressionExportedToRig(x) || reader.getExpressionControlIndex(x) != kNoControl ||
            reader.getExpressionAnimatedMapIndices(x).size() != 0u) {
            std::snprintf(note,
                          sizeof(note),
                          "expression %u: its own record is exported, driven or lists animated maps; the phase records "
                          "carry the phases', so the record's own are dropped",
                          static_cast<unsigned>(x));
            addNote(report, Report::Code::ExpressionOwnRecordStatesWhatPhasesCarry, note);
        }
        const std::uint16_t spelled = phaseRef.numSpelledPhases(g);
        for (std::uint16_t k = 0; k < spelled; ++k) {
            const std::uint16_t numbered = reader.getPhaseExpressionFunctionSourceExpressionPhase(
                reader.getExpressionFunctionIndex(phaseRef.recordOf(g, k)));
            if (numbered != k) {
                std::snprintf(note,
                              sizeof(note),
                              "expression %u: its phase records number phase %u as %u; the phases are stored by rank",
                              static_cast<unsigned>(x),
                              static_cast<unsigned>(k),
                              static_cast<unsigned>(numbered));
                addNote(report, Report::Code::ExpressionPhaseNumbersNotRanks, note);
                break;
            }
        }
    }

    const auto splitJointPid = gatherSingletonPids([&]() { return asConst(fragment).splitJoints(); }, alloc);
    const auto splitMapPid = gatherSingletonPids([&]() { return asConst(fragment).splitMaps(); }, alloc);

    // Owner lists: shaped in one structural transaction, then written.
    {
        auto lens = impl::makeVec<n2io::LengthType>(alloc);
        lens.reserve(static_cast<std::size_t>(numExpressions) + 1u);
        lens.push_back(numExpressions);
        for (std::uint16_t g = 0; g < numExpressions; ++g)
            lens.push_back(phaseRef.phases(g));
        if (!fragment.expressions().expressionPhaseIds().resize(lens.data(), static_cast<n2io::LengthType>(lens.size()))) {
            return passRefused("rdfExpressionPhasesToDNA3", "shaping the expressions' phase lists");
        }
        auto lists = fragment.expressions().expressionPhaseIds();
        for (std::uint16_t g = 0; g < numExpressions; ++g) {
            auto list = lists[g];
            const std::uint16_t phases = phaseRef.phases(g);
            for (std::uint16_t k = 0; k < phases; ++k)
                list[k] = phaseRef.pid(g, k);
        }
    }

    for (std::uint16_t g = 0; g < numExpressions; ++g) {
        const std::uint16_t x = phaseRef.indexOfExpression(g);
        const auto fType = reader.getExpressionFunctionType(x);
        const std::uint16_t fi = reader.getExpressionFunctionIndex(x);
        const std::uint16_t phases = phaseRef.phases(g);
        for (std::uint16_t k = 0; k < phases; ++k) {
            const std::uint32_t slot = phaseRef.slot(g, k);
            fragment.expressionPhases().functionTypes()[slot] = expressionFunctionTypeFromRDF(fType);
            switch (fType) {
            case rdf::ExpressionFunctionType::Split: {
                const std::uint16_t src = reader.getSplitExpressionFunctionSourceExpressionIndex(fi);
                {
                    auto ie = fragment.expressionPhases().inputPhaseIds()[slot];
                    if (!ie.resize(1u)) {
                        return passRefused("rdfExpressionPhasesToDNA3", "shaping a Split phase's input");
                    }
                    ie[0] = readOperand(phaseRef, OperandRead{src, g, k}, report);
                }
                const auto sj = reader.getSplitExpressionFunctionSplitJointsIndices(fi);
                {
                    auto sjb = fragment.expressionPhases().splitJointIds()[slot];
                    if (!sjb.resize(static_cast<n2io::LengthType>(sj.size()))) {
                        return passRefused("rdfExpressionPhasesToDNA3", "shaping a phase's split joints");
                    }
                    for (std::size_t j = 0; j < sj.size(); ++j) {
                        sjb[static_cast<std::uint32_t>(j)] =
                            sj[j] < splitJointPid.size() ? splitJointPid[sj[j]] : n2io::PersistentId{};
                    }
                }
                const auto sm = reader.getSplitExpressionFunctionSplitMapIndices(fi);
                {
                    auto smb = fragment.expressionPhases().splitMapIds()[slot];
                    if (!smb.resize(static_cast<n2io::LengthType>(sm.size()))) {
                        return passRefused("rdfExpressionPhasesToDNA3", "shaping a phase's split maps");
                    }
                    for (std::size_t j = 0; j < sm.size(); ++j) {
                        smb[static_cast<std::uint32_t>(j)] =
                            sm[j] < splitMapPid.size() ? splitMapPid[sm[j]] : n2io::PersistentId{};
                    }
                }
                break;
            }
            case rdf::ExpressionFunctionType::Subtract: {
                const std::uint16_t m = reader.getSubtractExpressionFunctionMinuendExpressionIndex(fi);
                const std::uint16_t s = reader.getSubtractExpressionFunctionSubtrahendExpressionIndex(fi);
                {
                    auto ie = fragment.expressionPhases().inputPhaseIds()[slot];
                    if (!ie.resize(2u)) {
                        return passRefused("rdfExpressionPhasesToDNA3", "shaping a Subtract phase's inputs");
                    }
                    ie[0] = readOperand(phaseRef, OperandRead{m, g, k}, report);
                    ie[1] = readOperand(phaseRef, OperandRead{s, g, k}, report);
                }
                {
                    auto mu = fragment.expressionPhases().multipliers()[slot];
                    if (!mu.resize(2u)) {
                        return passRefused("rdfExpressionPhasesToDNA3", "shaping a Subtract phase's multipliers");
                    }
                    mu[0] = reader.getSubtractExpressionFunctionMinuendMultiplier(fi);
                    mu[1] = -reader.getSubtractExpressionFunctionSubtrahendMultiplier(fi);
                }
                break;
            }
            case rdf::ExpressionFunctionType::Sum: {
                const auto ei = reader.getSumExpressionFunctionExpressionIndices(fi);
                const auto mv = reader.getSumExpressionFunctionMultipliers(fi);
                const std::size_t paired = pairsBothListsState(ei.size(), mv.size());
                {
                    auto ie = fragment.expressionPhases().inputPhaseIds()[slot];
                    if (!ie.resize(static_cast<n2io::LengthType>(paired))) {
                        return passRefused("rdfExpressionPhasesToDNA3", "shaping a Sum phase's inputs");
                    }
                    for (std::size_t j = 0; j < paired; ++j) {
                        ie[static_cast<std::uint32_t>(j)] = readOperand(phaseRef, OperandRead{ei[j], g, k}, report);
                    }
                }
                {
                    auto mu = fragment.expressionPhases().multipliers()[slot];
                    if (!mu.resize(static_cast<n2io::LengthType>(paired))) {
                        return passRefused("rdfExpressionPhasesToDNA3", "shaping a Sum phase's multipliers");
                    }
                    for (std::size_t j = 0; j < paired; ++j) {
                        mu[static_cast<std::uint32_t>(j)] = mv[j];
                    }
                }
                break;
            }
            case rdf::ExpressionFunctionType::NoOperation:
            case rdf::ExpressionFunctionType::Phase:
            case rdf::ExpressionFunctionType::Unspecified:
            default:
                break;
            }
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

// The name of phase `k` of the expression record `x` states, which no
// record spells: the name the RDF export gives its phase record.
impl::String unspelledPhaseName(const rdf::RigDefinitionReader& reader,
                                std::uint16_t x,
                                std::uint16_t k,
                                const pma::PolyAllocator<char>& alloc) {
    const auto own = reader.getExpressionName(x);
    auto name = impl::makeString(own.data(), own.size(), alloc);
    name.append(phaseRecordSuffix(k).text);
    return name;
}

}  // namespace

bool rdfExpressionToDNA3(const rdf::RigDefinitionReader& reader,
                         dna3::Fragment& fragment,
                         Report& report,
                         const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    if (reader.getExpressionCount() == 0u)
        return true;

    // RDF-global control idx -> DNA3 PID across ALL flavours in runtime-buffer order
    // [raw|psd|ml|rbf] (tables populated by rdfControlToDNA3, which runs first).
    const std::uint16_t numCtls = reader.getControlCount();
    pma::Vector<n2io::PersistentId> ctlIdxToPid(numCtls, n2io::PersistentId{}, alloc);
    {
        const auto rawPid = rawControlOrderOf(asConst(fragment), Format::RDF, alloc);
        const auto psdPid = psdControlOrderOf(asConst(fragment), Format::RDF, alloc);
        const auto mlPid = mlControlOrderOf(asConst(fragment), Format::RDF, alloc);
        const auto rbfPid = rbfControlOrderOf(asConst(fragment), Format::RDF, alloc);
        std::uint16_t rawK = 0, psdK = 0, mlK = 0, rbfK = 0;
        for (std::uint16_t i = 0; i < numCtls; ++i) {
            switch (reader.getControlType(i)) {
            case rdf::ControlType::Raw:
                if (rawK < rawPid.size())
                    ctlIdxToPid[i] = rawPid[rawK];
                ++rawK;
                break;
            case rdf::ControlType::PSD:
                if (psdK < psdPid.size())
                    ctlIdxToPid[i] = psdPid[psdK];
                ++psdK;
                break;
            case rdf::ControlType::ML:
                if (mlK < mlPid.size())
                    ctlIdxToPid[i] = mlPid[mlK];
                ++mlK;
                break;
            case rdf::ControlType::RBF:
                if (rbfK < rbfPid.size())
                    ctlIdxToPid[i] = rbfPid[rbfK];
                ++rbfK;
                break;
            case rdf::ControlType::Unspecified:
            default:
                break;
            }
        }
    }

    const PhaseImport shape{reader, asConst(fragment), alloc};
    const std::uint16_t numExpressions = shape.numExpressions();
    {
        auto xp = fragment.expressions();
        auto ids = xp.ids();
        auto names = xp.names();
        auto types = xp.types();
        // The phase lists are parallel to ids; empty until the phases exist.
        if (!ids.resize(numExpressions) || !names.resize(numExpressions) || !types.resize(numExpressions) ||
            !xp.expressionPhaseIds().resize(numExpressions)) {
            return passRefused("rdfExpressionToDNA3", "assigning the expression ids");
        }
        for (std::uint16_t g = 0; g < numExpressions; ++g) {
            const std::uint16_t x = shape.indexOfExpression(g);
            const auto nm = reader.getExpressionName(x);
            if (!writeStringToBuffer(names[g], nm.data(), nm.size())) {
                return passRefused("rdfExpressionToDNA3", "authoring an expression's name");
            }
            types[g] =
                expressionTypeFromRDF(reader.getExpressionType(x), rdfFunctionComputes(reader.getExpressionFunctionType(x)));
        }
    }
    const std::uint32_t numPhases = shape.length();
    if (numPhases == 0u)
        return true;
    {
        auto ph = fragment.expressionPhases();
        auto ids = ph.ids();
        auto names = ph.names();
        auto flags = ph.flags();
        auto driving = ph.drivingControlIds();
        if (!ids.resize(numPhases) || !names.resize(numPhases) || !flags.resize(numPhases) || !driving.resize(numPhases) ||
            !ph.functionTypes().resize(numPhases) || !ph.inputPhaseIds().resize(numPhases) ||
            !ph.multipliers().resize(numPhases) || !ph.splitJointIds().resize(numPhases) || !ph.splitMapIds().resize(numPhases)) {
            return passRefused("rdfExpressionToDNA3", "assigning the expression phase ids");
        }
        std::uint32_t slot = 0;
        for (std::uint16_t g = 0; g < numExpressions; ++g) {
            const std::uint16_t phases = shape.phases(g);
            for (std::uint16_t k = 0; k < phases; ++k, ++slot) {
                const std::uint16_t x = shape.recordOf(g, k);
                if (x == kNoExpression) {
                    const auto nm = unspelledPhaseName(reader, shape.indexOfExpression(g), k, alloc);
                    if (!writeStringToBuffer(names[slot], nm.data(), nm.size())) {
                        return passRefused("rdfExpressionToDNA3", "authoring an expression phase's name");
                    }
                    flags[slot] = 0u;
                    driving[slot] = n2io::PersistentId{};
                    continue;
                }
                const auto nm = reader.getExpressionName(x);
                if (!writeStringToBuffer(names[slot], nm.data(), nm.size())) {
                    return passRefused("rdfExpressionToDNA3", "authoring an expression phase's name");
                }
                flags[slot] = reader.getExpressionExportedToRig(x) ? dna3::objectFlags::Exported : 0u;
                const std::uint16_t ci = reader.getExpressionControlIndex(x);
                driving[slot] = ci < numCtls ? ctlIdxToPid[ci] : n2io::PersistentId{};
            }
        }
    }

    if (!rdfExpressionPhasesToDNA3(reader, fragment, report, alloc)) {
        return false;
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool rdfExpressionRegionsToDNA3(const rdf::RigDefinitionReader& reader,
                                dna3::Fragment& fragment,
                                Report& report,
                                const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numExpressions = reader.getExpressionCount();
    if (numExpressions == 0u)
        return true;
    const PhaseImport phaseRef{reader, asConst(fragment), alloc};
    const std::uint32_t numPhases = phaseRef.length();
    if (numPhases == 0u)
        return true;
    N2IO_IGNORE_USELESS_CAST_PUSH
    const auto regionPid = readFormatOrder(asConst(fragment), Format::RDF, kRegionKind.kind, alloc);
    const auto resolves = [&regionPid](std::uint16_t index) {
        return index < regionPid.size() && !(regionPid[index] == n2io::PersistentId{});
    };
    pma::Vector<PidVec> phasesOfRegion(regionPid.size(), impl::makeVec<n2io::PersistentId>(alloc), alloc);
    {
        const std::uint16_t expressions = phaseRef.numExpressions();
        for (std::uint16_t g = 0; g < expressions; ++g) {
            const std::uint16_t spelled = phaseRef.numSpelledPhases(g);
            for (std::uint16_t k = 0; k < spelled; ++k) {
                const auto indices = reader.getExpressionRegionIndices(phaseRef.recordOf(g, k));
                const n2io::PersistentId phase = phaseRef.pid(g, k);
                impl::DroppedIndices dropped;
                std::size_t repeated = 0;
                for (std::size_t i = 0; i < indices.size(); ++i) {
                    if (!resolves(indices[i])) {
                        dropped.add(i);
                        continue;
                    }
                    // The phases are walked once each, so a region listing
                    // this phase already holds it last.
                    auto& listed = phasesOfRegion[indices[i]];
                    if (!listed.empty() && listed.back() == phase) {
                        ++repeated;
                        continue;
                    }
                    listed.push_back(phase);
                }
                if (dropped.numIndices == 0u && repeated == 0u) {
                    continue;
                }
                char subject[48];
                std::snprintf(subject,
                              sizeof(subject),
                              "expression %u phase %u",
                              static_cast<unsigned>(phaseRef.indexOfExpression(g)),
                              static_cast<unsigned>(k));
                if (dropped.numIndices != 0u) {
                    impl::reportUnresolvedMembers(report, subject, "regions", dropped, "");
                }
                if (repeated != 0u) {
                    char note[160];
                    std::snprintf(note,
                                  sizeof(note),
                                  "%s: %u region(s) listed more than once; a part lists a phase once, the repeat is dropped",
                                  subject,
                                  static_cast<unsigned>(repeated));
                    addNote(report, Report::Code::ExpressionRegionListedMoreThanOnce, note);
                }
            }
        }
    }
    const bool listed = listOnParts(
        fragment,
        regionPid,
        kRegionKind.listed,
        [&phasesOfRegion](std::size_t g) -> const PidVec& { return phasesOfRegion[g]; },
        alloc);
    N2IO_IGNORE_USELESS_CAST_POP
    return listed;
}

bool rdfExpressionMeshDeformationToDNA3(const rdf::RigDefinitionReader& reader,
                                        dna3::Fragment& fragment,
                                        Report& report,
                                        const pma::PolyAllocator<char>& alloc) {
    if (reader.getExpressionCount() == 0u)
        return true;
    const PhaseImport phaseRef{reader, asConst(fragment), alloc};
    const std::uint16_t numExpressions = phaseRef.numExpressions();

    const auto meshPid = resolveMeshPidsByName(reader, fragment, alloc);
    const auto meshChunk = objectChunks(asConst(fragment), dna3::objects::Mesh, alloc);
    auto entriesOfChunk = impl::makeVec<pma::Vector<dna3::ExpressionPhaseMeshDeformation>>(alloc);
    // Per phase, the listings of the meshes that resolve, in RDF's mesh
    // order, and, folded, what the export writes on every record of the
    // expression.
    auto listedOfPhase = impl::makeVec<pma::Vector<RDFMeshDeformation>>(alloc);
    auto together = impl::makeVec<RDFMeshDeformation>(alloc);
    char note[224];
    for (std::uint16_t g = 0; g < numExpressions; ++g) {
        const std::uint16_t x = phaseRef.indexOfExpression(g);
        const std::uint16_t phases = phaseRef.phases(g);
        together.clear();
        if (listedOfPhase.size() < phases) {
            listedOfPhase.resize(phases);
        }
        const std::uint16_t numSpelled = phaseRef.numSpelledPhases(g);
        for (std::uint16_t k = 0; k < phases; ++k) {
            // RDF's phases share one list: a phase no record spells deforms
            // what the expression's own record lists, whose findings are
            // recorded at the first phase reading it.
            const std::uint16_t spelled = phaseRef.recordOf(g, k);
            const std::uint16_t record = spelled == kNoExpression ? x : spelled;
            const bool firstRead = spelled != kNoExpression || (k == numSpelled && phaseRef.recordOf(g, 0u) != x);
            const auto mi = reader.getExpressionMeshIndices(record);
            const auto dt = reader.getExpressionMeshDeformationTypes(record);
            bool meshOrdered = true;
            // An entry of a mesh the rig does not carry is kept with the
            // null id, which no export lists.
            impl::DroppedIndices unresolved;
            std::uint32_t repeated = 0;
            auto& listed = listedOfPhase[k];
            listed.clear();
            for (std::size_t i = 0; i < mi.size(); ++i) {
                dna3::ExpressionPhaseMeshDeformation entry{};
                entry.expressionPhaseId = phaseRef.pid(g, k);
                entry.meshId = mi[i] < meshPid.size() ? meshPid[mi[i]] : n2io::PersistentId{};
                entry.deformationType = deformationTypeFromRDF(i < dt.size() ? dt[i] : rdf::DeformationType::Unspecified);
                meshOrdered = meshOrdered && (i == 0u || mi[i - 1u] <= mi[i]);
                const n2io::UnitId chunk = entryChunk(meshChunk, entry.meshId);
                if (entriesOfChunk.size() <= chunk) {
                    entriesOfChunk.resize(static_cast<std::size_t>(chunk) + 1u);
                }
                auto& stored = entriesOfChunk[chunk];
                if (entry.meshId == n2io::PersistentId{}) {
                    unresolved.add(i);
                    stored.push_back(entry);
                    continue;
                }
                const std::uint16_t mesh = mi[i];
                const auto first = std::find_if(listed.begin(), listed.end(), [mesh](const RDFMeshDeformation& listing) {
                    return listing.mesh == mesh;
                });
                if (first == listed.end()) {
                    listed.push_back(RDFMeshDeformation{mesh, deformationTypeToRDF(entry.deformationType)});
                    stored.push_back(entry);
                    continue;
                }
                ++repeated;
                first->type = deformedTogether(first->type, deformationTypeToRDF(entry.deformationType));
                const auto held =
                    std::find_if(stored.rbegin(), stored.rend(), [&entry](const dna3::ExpressionPhaseMeshDeformation& earlier) {
                        return earlier.expressionPhaseId == entry.expressionPhaseId && earlier.meshId == entry.meshId;
                    });
                held->deformationType = deformationTypeFromRDF(first->type);
            }
            const bool paired = mi.size() == dt.size();
            if (!meshOrdered) {
                std::stable_sort(listed.begin(), listed.end(), [](const RDFMeshDeformation& l, const RDFMeshDeformation& r) {
                    return l.mesh < r.mesh;
                });
            }
            if (firstRead && (!meshOrdered || unresolved.numIndices != 0u || !paired || repeated != 0u)) {
                char subject[48];
                if (record == x) {
                    std::snprintf(subject, sizeof(subject), "expression %u", static_cast<unsigned>(x));
                } else {
                    std::snprintf(subject,
                                  sizeof(subject),
                                  "expression %u phase %u",
                                  static_cast<unsigned>(x),
                                  static_cast<unsigned>(k));
                }
                if (!paired) {
                    std::snprintf(note,
                                  sizeof(note),
                                  "%s: its record lists %u mesh(es) and %u deformation type(s), which pair by position; a "
                                  "mesh past the types is stored with no type and a type past the meshes is dropped",
                                  subject,
                                  static_cast<unsigned>(mi.size()),
                                  static_cast<unsigned>(dt.size()));
                    addNote(report, Report::Code::ExpressionMeshDeformationListsSizedApart, note);
                }
                impl::reportUnresolvedMembers(report, subject, "meshes", unresolved, "");
                if (repeated != 0u) {
                    std::snprintf(note,
                                  sizeof(note),
                                  "%s: %u mesh(es) listed more than once; a phase deforms a mesh once, by the kinds its "
                                  "listings state together",
                                  subject,
                                  repeated);
                    addNote(report, Report::Code::ExpressionMeshListedMoreThanOnce, note);
                }
                if (!meshOrdered) {
                    std::snprintf(note,
                                  sizeof(note),
                                  "%s: its mesh deformations are not listed in RDF's mesh order; the export lists them in "
                                  "that order",
                                  subject);
                    addNote(report, Report::Code::ExpressionMeshDeformationsOutOfMeshOrder, note);
                }
            }
            foldMeshDeformations(together, listed);
        }
        for (std::uint16_t k = 0; k < phases; ++k) {
            if (listedOfPhase[k] == together) {
                continue;
            }
            std::snprintf(note,
                          sizeof(note),
                          "expression %u phase %u: its record lists other mesh deformations than the expression's phase "
                          "records list together; RDF's phases share one list, so the export writes that list on the record",
                          static_cast<unsigned>(x),
                          static_cast<unsigned>(k));
            addNote(report, Report::Code::ExpressionPhaseMeshDeformationsNotShared, note);
        }
        // A phase no record spells stores the own record's lists.
        if (phaseRef.recordOf(g, 0u) == x || numSpelled < phases) {
            continue;
        }
        const auto mi = reader.getExpressionMeshIndices(x);
        const auto dt = reader.getExpressionMeshDeformationTypes(x);
        bool stated = mi.size() == together.size() && dt.size() == together.size();
        for (std::size_t i = 0; stated && i < together.size(); ++i) {
            stated = mi[i] == together[i].mesh && dt[i] == together[i].type;
        }
        if (!stated) {
            std::snprintf(note,
                          sizeof(note),
                          "expression %u: its own record's mesh deformation lists are not what its phase records list "
                          "together; the phases' are stored, so the record's own are dropped",
                          static_cast<unsigned>(x));
            addNote(report, Report::Code::ExpressionOwnRecordStatesWhatPhasesCarry, note);
        }
    }
    N2IO_IGNORE_USELESS_CAST_PUSH
    for (std::size_t chunk = 0; chunk < entriesOfChunk.size(); ++chunk) {
        const auto& stored = entriesOfChunk[chunk];
        if (stored.empty()) {
            continue;
        }
        auto entries = fragment.expressionPhaseMeshDeformations(static_cast<std::uint32_t>(chunk)).deformations();
        if (!entries.resize(static_cast<n2io::LengthType>(stored.size()))) {
            return passRefused("rdfExpressionMeshDeformationToDNA3", "shaping a chunk's phase mesh deformations");
        }
        for (std::size_t e = 0; e < stored.size(); ++e) {
            entries[static_cast<n2io::LengthType>(e)] = stored[e];
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool rdfPSDDefinitionToDNA3(const rdf::RigDefinitionReader& reader,
                            dna3::Fragment& fragment,
                            const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numPSDDefinitions = reader.getPSDDefinitionCount();
    if (numPSDDefinitions == 0u)
        return true;

    const PhaseImport phaseRef{reader, asConst(fragment), alloc};

    auto pd = fragment.psdDefinitions();
    auto ids = pd.ids();
    auto names = pd.names();
    auto cx = pd.complexExpressionPhaseIds();
    auto tg = pd.targetExpressionPhaseIds();
    auto co = pd.correctiveExpressionPhaseIds();
    if (!ids.resize(numPSDDefinitions) || !names.resize(numPSDDefinitions) || !cx.resize(numPSDDefinitions) ||
        !tg.resize(numPSDDefinitions) || !co.resize(numPSDDefinitions)) {
        return passRefused("rdfPSDDefinitionToDNA3", "assigning the PSD definition ids");
    }
    for (std::uint16_t g = 0; g < numPSDDefinitions; ++g) {
        const auto nm = reader.getPSDDefinitionName(g);
        if (!writeStringToBuffer(names[g], nm.data(), nm.size())) {
            return passRefused("rdfPSDDefinitionToDNA3", "authoring a PSD definition's name");
        }
        cx[g] = phaseRef.pid(reader.getPSDDefinitionComplexExpressionIndex(g));
        tg[g] = phaseRef.pid(reader.getPSDDefinitionTargetExpressionIndex(g));
        co[g] = phaseRef.pid(reader.getPSDDefinitionCorrectiveExpressionIndex(g));
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool rdfPSDNetToDNA3(const rdf::RigDefinitionReader& reader,
                     dna3::Fragment& fragment,
                     Report& report,
                     const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numPSDNets = reader.getPSDNetCount();
    if (numPSDNets == 0u) {
        // Recorded-empty is meaningful: this format enumerates no nets.
        recordFormatOrder(fragment, Format::RDF, objects::PSDNet, av::ConstArrayView<n2io::PersistentId>{});
        return true;
    }
    const std::uint16_t numLODs = reader.getLODCount();
    const dna3::Fragment& cfrag = fragment;
    const auto psdDefPid = gatherSingletonPids([&]() { return cfrag.psdDefinitions(); }, alloc);

    // The net's value lands on its PSDControl; RDF names the output
    // (expression, phase) instead. That corrective phase's driving control IS
    // the PSD control whenever RDF typed it PSD (every net of the reference
    // rigs). A phase driven by no control or by a non-PSD one gets one
    // PSDControl authored per net (named after the phase) and rewired as the
    // phase's driver; authored after rdfControlToDNA3 recorded the RDF
    // PSDControl order, it stays out of that order and the export never grows
    // RDF's control list with it.
    pma::Vector<n2io::PersistentId> outputControl(numPSDNets, n2io::PersistentId{}, alloc);
    auto authored = impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, std::uint8_t>>(alloc);
    {
        const std::uint32_t kGlobalChunk = rdfGlobalChunk(reader);
        auto isPsdControl = impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, std::uint8_t>>(alloc);
        forEachDefinedObject(cfrag,
                             dna3::objects::PSDControl,
                             [&](const n2io::PersistentId& id, const dna3algo::ObjectSlot& /*at*/) {
                                 const std::uint8_t present{1};
                                 isPsdControl.emplace(id, present);
                                 return true;
                             });
        const PhaseImport outputRef{reader, cfrag, alloc};
        auto authoredForSlot = impl::makeHashed<impl::KeyIndexMap>(alloc);
        for (std::uint16_t g = 0; g < numPSDNets; ++g) {
            const std::uint16_t e = reader.getPSDNetOutputExpressionIndex(g);
            const auto driving = outputRef.drivingControl(e);
            if (driving != n2io::PersistentId{} && isPsdControl.count(driving) != 0u) {
                outputControl[g] = driving;
                continue;
            }
            const std::uint32_t slot = outputRef.slot(e);
            if (slot == kNoPhaseSlot) {
                char note[160];
                std::snprintf(note,
                              sizeof(note),
                              "psdNet %u: output expression %u names no phase of the RDF; no control computes the net and it "
                              "is dropped",
                              static_cast<unsigned>(g),
                              static_cast<unsigned>(e));
                addNote(report, Report::Code::PSDNetOutputNamesNoPhase, note);
                continue;
            }
            const auto author = authoredForSlot.find(slot);
            if (author != authoredForSlot.end()) {
                outputControl[g] = outputControl[author->second];
                continue;
            }
            if (driving != n2io::PersistentId{}) {
                char note[224];
                std::snprintf(note,
                              sizeof(note),
                              "psdNet %u: output phase (%u, %u) is driven by a non-PSD control; a phase carries one driver, "
                              "so the net's authored PSD control displaces it and the export cannot restore the original "
                              "control index",
                              static_cast<unsigned>(g),
                              static_cast<unsigned>(outputRef.indexOfExpression(outputRef.expressionOf(e))),
                              static_cast<unsigned>(outputRef.phaseOf(e)));
                addNote(report, Report::Code::PSDNetOutputPhaseDrivenByOtherControl, note);
            }
            const auto psdSlot = cfrag.psdControls(kGlobalChunk).ids().length();
            if (!fragment.psdControls(kGlobalChunk).ids().resize(psdSlot + 1u) ||
                !fragment.psdControls(kGlobalChunk).names().resize(psdSlot + 1u)) {
                return passRefused("rdfPSDNetToDNA3", "assigning a PSD control's id");
            }
            {
                auto names = fragment.psdControls(kGlobalChunk).names();
                const auto nm = reader.getExpressionName(e);
                if (!writeStringToBuffer(names[psdSlot], nm.data(), nm.size())) {
                    return passRefused("rdfPSDNetToDNA3", "authoring a PSD control's name");
                }
            }
            const auto pid = cfrag.psdControls(kGlobalChunk).ids()[psdSlot];
            // The slot is the reader's: rdfExpressionToDNA3, which the import
            // runs ahead of this pass and whose refusal is the import's, sized
            // every phase column to the reader's phases.
            assert(slot < cfrag.expressionPhases().drivingControlIds().length());
            fragment.expressionPhases().drivingControlIds()[slot] = pid;
            authoredForSlot.emplace(slot, g);
            const std::uint8_t present{1};
            authored.emplace(pid, present);
            outputControl[g] = pid;
        }
    }

    {
        auto netOfControl = impl::makeHashed<impl::PidIndexMap>(alloc);
        for (std::uint16_t g = 0; g < numPSDNets; ++g) {
            if (outputControl[g] == n2io::PersistentId{}) {
                continue;
            }
            const auto first = netOfControl.emplace(outputControl[g], g);
            if (!first.second) {
                const auto nm = reader.getPSDNetName(g);
                const auto firstName = reader.getPSDNetName(static_cast<std::uint16_t>(first.first->second));
                std::fprintf(
                    stderr,
                    "rdfPSDNetToDNA3: RDF PSD nets %u \"%.*s\" and %u \"%.*s\" compute one PSD control; a control has one "
                    "net and the import refuses\n",
                    static_cast<unsigned>(first.first->second),
                    impl::printedLength<256>(firstName.size()),
                    firstName.data() != nullptr ? firstName.data() : "",
                    static_cast<unsigned>(g),
                    impl::printedLength<256>(nm.size()),
                    nm.data() != nullptr ? nm.data() : "");
                return false;
            }
        }
    }

    // Net inputs are stored control-space (the runtime product multiplies
    // CONTROL values): RDF's input (expression, phase) refs resolve to the
    // phases' driving controls (a corrective rewired above resolves to its
    // authored PSD control; a phase fed purely by a function row has none,
    // cannot be carried, and is reported where it is stored).
    const PhaseImport phaseRef{reader, cfrag, alloc};
    auto nets = impl::makeVec<PSDInputs>(alloc);
    nets.reserve(numPSDNets);
    for (std::uint16_t g = 0; g < numPSDNets; ++g) {
        nets.emplace_back();
        if (outputControl[g] == n2io::PersistentId{}) {
            continue;
        }
        PSDInputs& net = nets.back();
        const auto ie = reader.getPSDNetInputExpressionIndices(g);
        const auto values = reader.getPSDNetValues(g);
        const std::size_t pairs = pairsBothListsState("psdNet",
                                                      g,
                                                      "inputs",
                                                      ie.size(),
                                                      "values",
                                                      values.size(),
                                                      Report::Code::ParallelColumnsSizedApart,
                                                      report);
        net.inputs.reserve(pairs);
        impl::DroppedIndices unresolved;
        for (std::size_t k = 0; k < pairs; ++k) {
            const auto control = phaseRef.drivingControl(ie[k]);
            if (control == n2io::PersistentId{}) {
                unresolved.add(k);
            }
            net.inputs.push_back(control);
        }
        if (unresolved.numIndices != 0u) {
            char note[224];
            std::snprintf(note,
                          sizeof(note),
                          "psdNet %u: %zu input(s) %zu..%zu name a phase with no driving control, which control-space "
                          "storage cannot carry; stored null, exported as expression 0",
                          static_cast<unsigned>(g),
                          unresolved.numIndices,
                          unresolved.first,
                          unresolved.last);
            addNote(report, Report::Code::PSDNetInputsNameUndrivenPhase, note);
        }
        net.multipliers.assign(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(pairs));
    }

    // RDF's listing of net g, ascending; ownerLod(g) the highest, -1 when
    // none lists it.
    const auto netSet =
        rdfListings(numLODs, numPSDNets, [&reader](std::uint16_t lod) { return reader.getLODPSDNetIndices(lod); }, alloc);
    pma::Vector<std::int32_t> ownerLod(numPSDNets, -1, alloc);
    for (std::uint16_t g = 0; g < numPSDNets; ++g) {
        if (!netSet[g].empty()) {
            ownerLod[g] = static_cast<std::int32_t>(netSet[g].back());
        }
    }

    // A control this import authored has no stored net and takes RDF's.
    auto slots = objectSlots(cfrag, dna3::objects::PSDControl, alloc);
    auto written = impl::makeVec<std::uint16_t>(alloc);
    if (anyPSDNet(cfrag)) {
        const auto unnumbered = unnumberedObjects(cfrag, Format::RDF, kBufferControlTypes, alloc);
        auto claimed = impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, std::uint8_t>>(alloc);
        for (std::uint16_t g = 0; g < numPSDNets; ++g) {
            const auto control = outputControl[g];
            if (control == n2io::PersistentId{}) {
                continue;
            }
            if (authored.count(control) != 0u) {
                written.push_back(g);
                continue;
            }
            const auto nm = reader.getPSDNetName(g);
            const auto at = slots.find(control);
            if (at == slots.end()) {
                std::fprintf(stderr,
                             "rdfPSDNetToDNA3: merge aborted - RDF PSD net %u \"%.*s\" computes a PSD control the "
                             "already-imported rig does not hold; the pair is not a lossless match\n",
                             g,
                             impl::printedLength<256>(nm.size()),
                             nm.data() != nullptr ? nm.data() : "");
                return false;
            }
            const auto stored = cfrag.psdControls(at->second.unit);
            if (psdInputControlsOf(stored, at->second.slot).length() == 0u) {
                std::fprintf(stderr,
                             "rdfPSDNetToDNA3: merge aborted - RDF PSD net %u \"%.*s\" computes a PSD control the "
                             "already-imported rig states no net for; the pair is not a lossless match\n",
                             g,
                             impl::printedLength<256>(nm.size()),
                             nm.data() != nullptr ? nm.data() : "");
                return false;
            }
            if (!samePSDInputs(stored, at->second.slot, nets[g], unnumbered)) {
                std::fprintf(stderr,
                             "rdfPSDNetToDNA3: merge aborted - RDF PSD net %u \"%.*s\" states other inputs or multipliers than "
                             "the already-imported rig's PSD control carries; the pair is not a lossless match\n",
                             g,
                             impl::printedLength<256>(nm.size()),
                             nm.data() != nullptr ? nm.data() : "");
                return false;
            }
            const std::uint8_t present{1};
            claimed.emplace(control, present);
        }
        if (!everyStoredPSDNetClaimed("rdfPSDNetToDNA3", cfrag, Format::RDF, claimed, unnumbered)) {
            return false;
        }
    } else {
        for (std::uint16_t g = 0; g < numPSDNets; ++g) {
            if (!(outputControl[g] == n2io::PersistentId{})) {
                written.push_back(g);
            }
        }
    }

    // Every unit holding a written net's control takes its net columns
    // whole, the other controls' rows as they are.
    if (!written.empty()) {
        auto netOfControl = impl::makeHashed<impl::PidIndexMap>(alloc);
        for (std::size_t k = 0; k < written.size(); ++k) {
            netOfControl.emplace(outputControl[written[k]], written[k]);
        }
        for (n2io::UnitId chunk = 0u; chunk < chunkSpanOf(cfrag); ++chunk) {
            const auto ids = cfrag.psdControls(chunk).ids();
            bool touched = false;
            for (n2io::LengthType i = 0; i < ids.length() && !touched; ++i) {
                touched = netOfControl.count(ids[i]) != 0u;
            }
            if (!touched) {
                continue;
            }
            auto rows = impl::makeVec<PSDInputs>(alloc);
            rows.reserve(static_cast<std::size_t>(ids.length()));
            for (n2io::LengthType i = 0; i < ids.length(); ++i) {
                const auto it = netOfControl.find(cfrag.psdControls(chunk).ids()[i]);
                if (it != netOfControl.end()) {
                    rows.push_back(nets[it->second]);
                } else {
                    rows.push_back(copyPSDInputs(cfrag.psdControls(chunk), i, alloc));
                }
            }
            if (!writePSDInputsColumns(
                    fragment.psdControls(chunk),
                    [&rows](n2io::LengthType i) -> const PSDInputs& { return rows[static_cast<std::size_t>(i)]; },
                    alloc)) {
                return passRefused("rdfPSDNetToDNA3", "authoring the nets of a LOD's PSD controls");
            }
        }
    }

    {
        auto listed = impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, std::uint16_t>>(alloc);
        for (std::uint16_t g = 0; g < numPSDNets; ++g) {
            if (!(outputControl[g] == n2io::PersistentId{}) && ownerLod[g] >= 0) {
                const std::uint16_t owner = static_cast<std::uint16_t>(ownerLod[g]);
                listed.emplace(outputControl[g], owner);
            }
        }
        if (!impl::placeRDFListedPSDControls(fragment, listed, "rdfPSDNetToDNA3", alloc)) {
            return false;
        }
    }
    slots = objectSlots(cfrag, dna3::objects::PSDControl, alloc);
    for (std::uint16_t g = 0; g < numPSDNets; ++g) {
        const auto control = outputControl[g];
        if (control == n2io::PersistentId{}) {
            continue;
        }
        const auto at = slots.find(control);
        if (at == slots.end()) {
            continue;
        }
        if (!recordListing(fragment, Format::RDF, dna3::units::psdControlIdTable, at->second.unit, numLODs, control, netSet[g])) {
            std::fprintf(stderr,
                         "rdfPSDNetToDNA3: recording RDF's LOD listing of PSD net %u as its control's LOD set refused; the "
                         "import refuses\n",
                         g);
            return false;
        }
    }

    DerivedPSDDefinitions derivedDefinitions{alloc};
    dna3algo::psdDefinitions(cfrag, &derivedDefinitions, alloc.getMemoryResource());
    for (std::uint16_t g = 0; g < numPSDNets; ++g) {
        if (outputControl[g] == n2io::PersistentId{}) {
            continue;
        }
        const std::uint16_t defIdx = reader.getPSDNetPSDDefinitionIndex(g);
        const auto stored = defIdx < psdDefPid.size() ? psdDefPid[defIdx] : n2io::PersistentId{};
        const auto derived = derivedDefinitions.of(outputControl[g]);
        if (derived == stored) {
            continue;
        }
        std::size_t derivedIdx = psdDefPid.size();
        for (std::size_t d = 0; d < psdDefPid.size() && derivedIdx == psdDefPid.size(); ++d) {
            if (psdDefPid[d] == derived) {
                derivedIdx = d;
            }
        }
        char note[160];
        if (derivedIdx < psdDefPid.size()) {
            std::snprintf(note,
                          sizeof(note),
                          "psdNet %u: names PSD definition %u but its output derives definition %u; the export writes the "
                          "derived one",
                          static_cast<unsigned>(g),
                          static_cast<unsigned>(defIdx),
                          static_cast<unsigned>(derivedIdx));
            addNote(report, Report::Code::PSDNetDefinitionOtherThanDerived, note);
        } else {
            std::snprintf(note,
                          sizeof(note),
                          "psdNet %u: names PSD definition %u but its output derives none; the export writes 0",
                          static_cast<unsigned>(g),
                          static_cast<unsigned>(defIdx));
            addNote(report, Report::Code::PSDNetDefinitionUnderived, note);
        }
    }

    auto netControls = impl::makeVec<n2io::PersistentId>(alloc);
    auto netNames = impl::makeVec<impl::String>(alloc);
    for (std::uint16_t g = 0; g < numPSDNets; ++g) {
        if (outputControl[g] == n2io::PersistentId{}) {
            continue;
        }
        netControls.push_back(outputControl[g]);
        const auto nm = reader.getPSDNetName(g);
        netNames.push_back(impl::makeString(nm.data(), nm.size(), alloc));
    }
    if (recordFormatOrder(fragment, Format::RDF, objects::PSDNet, netControls, netNames) == n2io::kInvalidSlot) {
        return passRefused("rdfPSDNetToDNA3", "recording RDF's PSD net order");
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool rdfTwistToDNA3(const rdf::RigDefinitionReader& reader,
                    dna3::Fragment& fragment,
                    Report& report,
                    const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numTwists = reader.getTwistCount();
    if (numTwists == 0u)
        return true;
    const auto jointPid = resolveExistingPids(
        asConst(fragment),
        Format::RDF,
        dna3::objects::Joint,
        [&](std::uint32_t L) { return asConst(fragment).joints(L); },
        reader.getJointCount(),
        [&](std::uint16_t i) { return reader.getJointName(i); },
        alloc);
    auto resolve = [&](const av::ConstArrayView<std::uint16_t>& indices) {
        auto pids = impl::makeVec<n2io::PersistentId>(alloc);
        for (std::size_t k = 0; k < indices.size(); ++k) {
            pids.push_back(indices[k] < jointPid.size() ? jointPid[indices[k]] : n2io::PersistentId{});
        }
        return pids;
    };
    const auto stored = legacyTwistSetups(asConst(fragment), Format::RDF, ShortSetupKey::ComparedSetup, alloc);
    const auto unnumbered = unnumberedSetupJoints(asConst(fragment), Format::RDF, alloc);
    // RDF carries no form; the form legacy RigLogic applies is CounterRotation
    // when a swing shares the input joints in order.
    auto order = impl::makeVec<n2io::PersistentId>(alloc);
    for (std::uint16_t g = 0; g < numTwists; ++g) {
        const auto in = reader.getTwistInputJointIndices(g);
        bool shared = false;
        for (std::uint16_t s = 0; s < reader.getSwingCount() && in.size() != 0u && !shared; ++s) {
            const auto swingIn = reader.getSwingInputJointIndices(s);
            shared = swingIn == in;
        }
        const auto out = reader.getTwistOutputJointIndices(g);
        dna3::TwistWeight weight;
        weight.positive = kRDFBlendWeight;
        weight.negative = kRDFBlendWeight;
        auto weights = impl::makeVec<dna3::TwistWeight>(alloc);
        weights.assign(out.size(), weight);
        if (!placeTwist("importRDFBytes",
                        "RDF",
                        fragment,
                        stored,
                        unnumbered,
                        "",
                        0u,
                        dna3::TwistAxis::Invalid,
                        resolve(in),
                        resolve(out),
                        weights,
                        false,
                        shared ? dna3::BlendType::CounterRotation : dna3::BlendType::Direct,
                        order,
                        report,
                        alloc)) {
            return false;
        }
    }
    recordFormatOrder(fragment, Format::RDF, dna3::objects::Twist, order);
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool rdfSwingToDNA3(const rdf::RigDefinitionReader& reader,
                    dna3::Fragment& fragment,
                    Report& report,
                    const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numSwings = reader.getSwingCount();
    if (numSwings == 0u)
        return true;
    const auto jointPid = resolveExistingPids(
        asConst(fragment),
        Format::RDF,
        dna3::objects::Joint,
        [&](std::uint32_t L) { return asConst(fragment).joints(L); },
        reader.getJointCount(),
        [&](std::uint16_t i) { return reader.getJointName(i); },
        alloc);
    auto resolve = [&](const av::ConstArrayView<std::uint16_t>& indices) {
        auto pids = impl::makeVec<n2io::PersistentId>(alloc);
        for (std::size_t k = 0; k < indices.size(); ++k) {
            pids.push_back(indices[k] < jointPid.size() ? jointPid[indices[k]] : n2io::PersistentId{});
        }
        return pids;
    };
    const auto stored = legacySwingSetups(asConst(fragment), Format::RDF, ShortSetupKey::ComparedSetup, alloc);
    const auto unnumbered = unnumberedSetupJoints(asConst(fragment), Format::RDF, alloc);
    auto order = impl::makeVec<n2io::PersistentId>(alloc);
    for (std::uint16_t g = 0; g < numSwings; ++g) {
        const auto out = reader.getSwingOutputJointIndices(g);
        auto weights = impl::makeVec<float>(alloc);
        weights.assign(out.size(), kRDFBlendWeight);
        if (!placeSwing("importRDFBytes",
                        "RDF",
                        fragment,
                        stored,
                        unnumbered,
                        "",
                        0u,
                        dna3::TwistAxis::Invalid,
                        resolve(reader.getSwingInputJointIndices(g)),
                        resolve(out),
                        weights,
                        false,
                        dna3::BlendType::CounterRotation,
                        order,
                        report,
                        alloc)) {
            return false;
        }
    }
    recordFormatOrder(fragment, Format::RDF, dna3::objects::Swing, order);
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

// What RDF pose `pose` states: an input the raw control it indexes
// (`rawControls`, the id of each RDF raw control - null for one a merge
// left unpaired), an output the control driving
// the first phase of the expression it names; one past the raw controls, or
// naming a phase with no driving control or one driven by no RBF control,
// is dropped under `report`. RDF's validator bounds an input by the raw
// control count, where a DNA input indexes the whole runtime buffer.
static void rdfRBFPoseFacts(const rdf::RigDefinitionReader& reader,
                            std::uint16_t pose,
                            const PidVec& rawControls,
                            const PhaseImport& phaseRef,
                            Report& report,
                            RBFPoseFacts& facts) {
    const auto in = reader.getRBFPoseInputRawControlIndices(pose);
    impl::DroppedIndices droppedInputs;
    for (std::size_t k = 0; k < in.size(); ++k) {
        if (in[k] < rawControls.size()) {
            facts.inputs.push_back(rawControls[in[k]]);
        } else {
            droppedInputs.add(k);
        }
    }
    impl::reportUnresolvedMembers(report, "rbfPose", pose, "inputs", droppedInputs, "");
    const auto out = reader.getRBFPoseOutputExpressionIndices(pose);
    impl::DroppedIndices droppedOutputs;
    impl::DroppedIndices notRBFOutputs;
    for (std::size_t k = 0; k < out.size(); ++k) {
        const auto control = phaseRef.drivingControl(out[k]);
        if (control == n2io::PersistentId{}) {
            droppedOutputs.add(k);
        } else if (control.objectType() != dna3::objects::RBFControl) {
            notRBFOutputs.add(k);
        } else {
            facts.outputs.push_back(control);
        }
    }
    impl::reportUnresolvedMembers(report, "rbfPose", pose, "outputs", droppedOutputs, "");
    impl::reportUnresolvedMembers(report,
                                  "rbfPose",
                                  pose,
                                  "outputs",
                                  notRBFOutputs,
                                  "",
                                  Report::Code::RBFPoseOutputsNameNoRBFControl);
}

// One Loss entry per RDF raw control a merge left unpaired (null in
// `rawControls`, indexed in RDF's raw-control order) that RDF poses read:
// rdfRBFPoseFacts keeps each such input as the null id.
static void reportUnpairedRawControlInputs(const rdf::RigDefinitionReader& reader, const PidVec& rawControls, Report& report) {
    if (std::find(rawControls.begin(), rawControls.end(), n2io::PersistentId{}) == rawControls.end()) {
        return;
    }
    const std::uint16_t numControls = reader.getControlCount();
    const std::uint16_t numPoses = reader.getRBFPoseCount();
    std::size_t raw = 0;
    for (std::uint16_t c = 0; c < numControls && raw < rawControls.size(); ++c) {
        if (reader.getControlType(c) != rdf::ControlType::Raw) {
            continue;
        }
        const std::size_t ordinal = raw++;
        if (!(rawControls[ordinal] == n2io::PersistentId{})) {
            continue;
        }
        std::size_t numReading = 0;
        for (std::uint16_t g = 0; g < numPoses; ++g) {
            const auto in = reader.getRBFPoseInputRawControlIndices(g);
            if (std::find(in.begin(), in.end(), ordinal) != in.end()) {
                ++numReading;
            }
        }
        if (numReading == 0u) {
            continue;
        }
        const auto name = reader.getControlName(c);
        char note[320];
        std::snprintf(note,
                      sizeof(note),
                      "rawControl %zu \"%.*s\": pairs with no raw control the rig carries; the inputs of %zu RBF pose(s) "
                      "naming it are stored as the null id",
                      ordinal,
                      impl::printedLength<256>(name.size()),
                      name.data(),
                      numReading);
        addNote(report, Report::Code::RBFPoseInputsNameUnpairedRawControl, note);
    }
}

bool rdfRBFPoseToDNA3(const rdf::RigDefinitionReader& reader,
                      dna3::Fragment& fragment,
                      PidVec& poses,
                      Report& report,
                      const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numRBFPoses = reader.getRBFPoseCount();
    poses.clear();
    if (numRBFPoses == 0u)
        return true;
    const auto rawCtlPid = rawControlOrderOf(asConst(fragment), Format::RDF, alloc);
    const PhaseImport phaseRef{reader, asConst(fragment), alloc};
    reportUnpairedRawControlInputs(reader, rawCtlPid, report);

    // RDF carries no per-LOD RBF activation - poses are global, so an
    // RDF-sourced pose is stored in chunk numLODs - 1, active at every LOD
    // (the DNA importer places a pose in its referencing solvers' chunk; the
    // exports gather from every chunk), one entry per pose as
    // RBFPoseIdTableUnit stores it.
    const std::uint16_t numPoseLODs = reader.getLODCount();
    const std::uint32_t poseChunk = (numPoseLODs > 0u) ? static_cast<std::uint32_t>(numPoseLODs - 1u) : 0u;
    auto pv = fragment.rbfPoses(poseChunk);
    auto ids = pv.ids();
    auto names = pv.names();
    auto ins = pv.inputControlIds();
    auto outs = pv.outputRBFControlIds();
    // Sized though RDF holds neither column: consumers index them by pose in lockstep
    // with `ids`, so leaving them empty strands those reads out of bounds.
    auto scales = pv.scales();
    auto ws = pv.outputControlWeights();
    if (!ids.resize(numRBFPoses) || !names.resize(numRBFPoses) || !ins.resize(numRBFPoses) || !outs.resize(numRBFPoses) ||
        !scales.resize(numRBFPoses) || !ws.resize(numRBFPoses)) {
        return passRefused("rdfRBFPoseToDNA3", "assigning the RBF pose ids");
    }
    RBFPoseFacts facts{impl::makeVec<n2io::PersistentId>(alloc), impl::makeVec<n2io::PersistentId>(alloc)};
    // Ragged-row resizes can relocate the RBFPose unit, stranding captured inner Buffers;
    // scope each row so it is fully written before the next resize runs.
    for (std::uint16_t g = 0; g < numRBFPoses; ++g) {
        const auto nm = reader.getRBFPoseName(g);
        {
            if (!writeStringToBuffer(names[g], nm.data(), nm.size())) {
                return passRefused("rdfRBFPoseToDNA3", "authoring an RBF pose's name");
            }
        }

        scales[g] = kRestoredRBFPoseScale;

        facts.inputs.clear();
        facts.outputs.clear();
        rdfRBFPoseFacts(reader, g, rawCtlPid, phaseRef, report, facts);
        {
            auto irow = ins[g];
            if (!irow.resize(static_cast<n2io::LengthType>(facts.inputs.size()))) {
                return passRefused("rdfRBFPoseToDNA3", "shaping an RBF pose's inputs");
            }
            for (std::uint32_t k = 0; k < facts.inputs.size(); ++k) {
                irow[k] = facts.inputs[k];
            }
        }
        {
            auto orow = outs[g];
            if (!orow.resize(static_cast<n2io::LengthType>(facts.outputs.size()))) {
                return passRefused("rdfRBFPoseToDNA3", "shaping an RBF pose's outputs");
            }
            for (std::uint32_t k = 0; k < facts.outputs.size(); ++k) {
                orow[k] = facts.outputs[k];
            }
        }
        {
            // outputControlWeights is ParallelTo<OutputRBFControlIds>: orow's
            // resize sized this row.
            auto wrow = ws[g];
            for (std::uint32_t k = 0; k < facts.outputs.size(); ++k) {
                wrow[k] = kRestoredRBFOutputControlWeight;
            }
        }
    }
    const auto assigned = asConst(fragment).rbfPoses(poseChunk).ids();
    for (std::uint16_t g = 0; g < numRBFPoses && g < assigned.length(); ++g) {
        poses.push_back(assigned[g]);
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

// The driver rows the inputs of RDF solver `solver` author, appended: each
// input's category authors its complete row family, once per (joint,
// category) - a repeated input carries nothing more, as RDF stores no driver
// values. `jointPid` is the id of each RDF joint; an input past it names
// no joint and authors its rows on the null id.
static void rdfSolverDriverRows(const rdf::RigDefinitionReader& reader,
                                std::uint16_t solver,
                                const PidVec& jointPid,
                                PidVec& rowJoints,
                                pma::Vector<dna3::JointAttribute>& rowAttributes) {
    const auto jn = reader.getRBFSolverInputJointIndices(solver);
    const auto at = reader.getRBFSolverInputJointAttributes(solver);
    const auto rp = reader.getRBFSolverInputJointAttributeRepresentations(solver);
    for (std::size_t k = 0; k < jn.size(); ++k) {
        const auto joint = jn[k] < jointPid.size() ? jointPid[jn[k]] : n2io::PersistentId{};
        const auto category = k < at.size() ? at[k] : rdf::JointAttributeType::Unspecified;
        bool repeated = false;
        for (std::size_t e = 0; e < k && !repeated; ++e) {
            repeated = jn[e] == jn[k] && (e < at.size() ? at[e] : rdf::JointAttributeType::Unspecified) == category;
        }
        if (repeated) {
            continue;
        }
        const auto family = familyRowsOf(category, k < rp.size() ? rp[k] : rdf::JointAttributeRepresentation::Unspecified);
        for (std::uint32_t c = 0; c < family.length; ++c) {
            rowJoints.push_back(joint);
            rowAttributes.push_back(family.attributes[c]);
        }
    }
}

// What RDF solver `solver` states: its enums, its output poses (`poses`,
// the id of each RDF pose; an index past them the null id) and the driver
// rows its inputs author (`joints`, the id of each RDF joint).
static void rdfRBFSolverFacts(const rdf::RigDefinitionReader& reader,
                              std::uint16_t solver,
                              const PidVec& poses,
                              const PidVec& joints,
                              RBFSolverFacts& facts) {
    facts.type = rbfSolverTypeFromRDF(reader.getRBFSolverType(solver));
    facts.distanceMethod = rbfDistanceMethodFromRDF(reader.getRBFSolverDistanceMethod(solver));
    facts.functionType = rbfFunctionTypeFromRDF(reader.getRBFSolverFunctionType(solver));
    const auto op = reader.getRBFSolverOutputPoseIndices(solver);
    for (std::size_t k = 0; k < op.size(); ++k) {
        facts.poses.push_back(op[k] < poses.size() ? poses[op[k]] : n2io::PersistentId{});
    }
    rdfSolverDriverRows(reader, solver, joints, facts.rowJoints, facts.rowAttributes);
}

bool rdfRBFSolverToDNA3(const rdf::RigDefinitionReader& reader,
                        dna3::Fragment& fragment,
                        const PidVec& poses,
                        PidVec& solvers,
                        const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numRBFSolvers = reader.getRBFSolverCount();
    solvers.clear();
    if (numRBFSolvers == 0u)
        return true;
    const auto jointPid = resolveExistingPids(
        asConst(fragment),
        Format::RDF,
        dna3::objects::Joint,
        [&](std::uint32_t L) { return asConst(fragment).joints(L); },
        reader.getJointCount(),
        [&](std::uint16_t i) { return reader.getJointName(i); },
        alloc);

    // Global in RDF: stored once in chunk numLODs - 1, active at every LOD.
    const std::uint16_t numSolverLODs = reader.getLODCount();
    const std::uint32_t solverChunk = (numSolverLODs > 0u) ? static_cast<std::uint32_t>(numSolverLODs - 1u) : 0u;
    auto sv = fragment.rbfSolvers(solverChunk);
    auto ids = sv.ids();
    auto names = sv.names();
    auto types = sv.solverTypes();
    auto dms = sv.distanceMethods();
    auto fts = sv.functionTypes();
    auto rowJointsCol = sv.jointIds();
    auto rowAttributesCol = sv.attributes();
    auto poseLists = sv.rbfPoseIds();
    if (!ids.resize(numRBFSolvers) || !names.resize(numRBFSolvers) || !types.resize(numRBFSolvers) ||
        !dms.resize(numRBFSolvers) || !fts.resize(numRBFSolvers) || !rowJointsCol.resize(numRBFSolvers) ||
        !rowAttributesCol.resize(numRBFSolvers) || !poseLists.resize(numRBFSolvers)) {
        return passRefused("rdfRBFSolverToDNA3", "assigning the RBF solver ids");
    }
    RBFSolverFacts facts{dna3::RBFSolverType::Invalid,
                         dna3::RBFDistanceMethod::Invalid,
                         dna3::RBFFunctionType::Invalid,
                         impl::makeVec<n2io::PersistentId>(alloc),
                         impl::makeVec<n2io::PersistentId>(alloc),
                         impl::makeVec<dna3::JointAttribute>(alloc)};
    for (std::uint16_t g = 0; g < numRBFSolvers; ++g) {
        const auto nm = reader.getRBFSolverName(g);
        if (!writeStringToBuffer(names[g], nm.data(), nm.size())) {
            return passRefused("rdfRBFSolverToDNA3", "authoring an RBF solver's name");
        }
        facts.poses.clear();
        facts.rowJoints.clear();
        facts.rowAttributes.clear();
        rdfRBFSolverFacts(reader, g, poses, jointPid, facts);
        types[g] = facts.type;
        dms[g] = facts.distanceMethod;
        fts[g] = facts.functionType;
        // RDF holds the solver's definition alone: none of the configuration
        // only an evaluator reads, and no deltas - the anchors are shaped
        // under Propagation::Off, which materializes no matrix over them.
        {
            auto row = poseLists[g];
            if (!row.resize(static_cast<n2io::LengthType>(facts.poses.size()), n2io::Propagation::Off)) {
                return passRefused("rdfRBFSolverToDNA3", "shaping an RBF solver's poses");
            }
            for (std::size_t k = 0; k < facts.poses.size(); ++k) {
                row[static_cast<std::uint32_t>(k)] = facts.poses[k];
            }
        }
        {
            const auto numRows = static_cast<n2io::LengthType>(facts.rowJoints.size());
            {
                auto row = rowJointsCol[g];
                if (!row.resize(numRows, n2io::Propagation::Off)) {
                    return passRefused("rdfRBFSolverToDNA3", "shaping an RBF solver's row joints");
                }
                for (std::size_t r = 0; r < numRows; ++r)
                    row[r] = facts.rowJoints[r];
            }
            {
                auto row = rowAttributesCol[g];
                if (!row.resize(numRows)) {
                    return passRefused("rdfRBFSolverToDNA3", "shaping an RBF solver's row attributes");
                }
                for (std::size_t r = 0; r < numRows; ++r)
                    row[r] = facts.rowAttributes[r];
            }
        }
    }
    const auto assigned = asConst(fragment).rbfSolvers(solverChunk).ids();
    for (std::uint16_t g = 0; g < numRBFSolvers && g < assigned.length(); ++g) {
        solvers.push_back(assigned[g]);
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

dna3::ShaderType shaderTypeFromRDF(rdf::ShaderType t) {
    switch (t) {
    case rdf::ShaderType::Blinn:
        return dna3::ShaderType::Blinn;
    case rdf::ShaderType::DX11:
        return dna3::ShaderType::DX11;
    case rdf::ShaderType::Unspecified:
    default:
        return dna3::ShaderType::Invalid;
    }
}

rdf::ShaderType shaderTypeToRDF(dna3::ShaderType t) {
    switch (t) {
    case dna3::ShaderType::Blinn:
        return rdf::ShaderType::Blinn;
    case dna3::ShaderType::DX11:
        return rdf::ShaderType::DX11;
    case dna3::ShaderType::Invalid:
    default:
        return rdf::ShaderType::Unspecified;
    }
}

bool rdfTextureMapTypeToDNA3(const rdf::RigDefinitionReader& reader, dna3::Fragment& fragment) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numTextureMapTypes = reader.getTextureMapTypeCount();
    if (numTextureMapTypes == 0u)
        return true;
    auto v = fragment.textureMapTypes();
    auto ids = v.ids();
    auto names = v.names();
    if (!ids.resize(numTextureMapTypes) || !names.resize(numTextureMapTypes)) {
        return passRefused("rdfTextureMapTypeToDNA3", "assigning the texture map type ids");
    }
    for (std::uint16_t g = 0; g < numTextureMapTypes; ++g) {
        const auto nm = reader.getTextureMapTypeName(g);
        if (!writeStringToBuffer(names[g], nm.data(), nm.size())) {
            return passRefused("rdfTextureMapTypeToDNA3", "authoring a texture map type's name");
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool rdfTextureMapToDNA3(const rdf::RigDefinitionReader& reader,
                         dna3::Fragment& fragment,
                         const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numTextureMaps = reader.getTextureMapCount();
    if (numTextureMaps == 0u)
        return true;
    const auto tmtPid = gatherSingletonPids([&]() { return asConst(fragment).textureMapTypes(); }, alloc);
    auto v = fragment.textureMaps();
    auto ids = v.ids();
    auto names = v.names();
    auto textureMapTypeIds = v.textureMapTypeIds();
    auto isBase = v.isBaseFlags();
    if (!ids.resize(numTextureMaps) || !names.resize(numTextureMaps) || !textureMapTypeIds.resize(numTextureMaps) ||
        !isBase.resize(numTextureMaps)) {
        return passRefused("rdfTextureMapToDNA3", "assigning the texture map ids");
    }
    for (std::uint16_t g = 0; g < numTextureMaps; ++g) {
        const auto nm = reader.getTextureMapName(g);
        if (!writeStringToBuffer(names[g], nm.data(), nm.size())) {
            return passRefused("rdfTextureMapToDNA3", "authoring a texture map's name");
        }
        const std::uint16_t ti = reader.getTextureMapTypeIndex(g);
        textureMapTypeIds[g] = ti < tmtPid.size() ? tmtPid[ti] : n2io::PersistentId{};
        isBase[g] = reader.getTextureMapBase(g) ? 1u : 0u;
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool rdfTextureMaskToDNA3(const rdf::RigDefinitionReader& reader, dna3::Fragment& fragment) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numTextureMasks = reader.getTextureMaskCount();
    if (numTextureMasks == 0u)
        return true;
    auto v = fragment.textureMasks();
    auto ids = v.ids();
    auto names = v.names();
    if (!ids.resize(numTextureMasks) || !names.resize(numTextureMasks)) {
        return passRefused("rdfTextureMaskToDNA3", "assigning the texture mask ids");
    }
    for (std::uint16_t g = 0; g < numTextureMasks; ++g) {
        const auto nm = reader.getTextureMaskName(g);
        if (!writeStringToBuffer(names[g], nm.data(), nm.size())) {
            return passRefused("rdfTextureMaskToDNA3", "authoring a texture mask's name");
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool rdfShaderToDNA3(const rdf::RigDefinitionReader& reader, dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numShaders = reader.getShaderCount();
    if (numShaders == 0u)
        return true;
    const auto tmtPid = gatherSingletonPids([&]() { return asConst(fragment).textureMapTypes(); }, alloc);

    {
        auto sh = fragment.shaders();
        auto ids = sh.ids();
        auto names = sh.names();
        auto types = sh.types();
        if (!ids.resize(numShaders) || !names.resize(numShaders) || !types.resize(numShaders) ||
            !sh.inputs().resize(numShaders) || !sh.parameters().resize(numShaders)) {
            return passRefused("rdfShaderToDNA3", "assigning the shader ids");
        }
        for (std::uint16_t g = 0; g < numShaders; ++g) {
            const auto nm = reader.getShaderName(g);
            if (!writeStringToBuffer(names[g], nm.data(), nm.size())) {
                return passRefused("rdfShaderToDNA3", "authoring a shader's name");
            }
            types[g] = shaderTypeFromRDF(reader.getShaderType(g));
        }
    }

    for (std::uint16_t g = 0; g < numShaders; ++g) {
        // Resolve pooled inputs / params into plain vectors first (avoid holding pool + inline view buffers simultaneously).
        const auto inIdx = reader.getShaderInputIndices(g);
        auto inNames = impl::makeVec<impl::String>(alloc);
        inNames.resize(inIdx.size());
        pma::Vector<n2io::PersistentId> inTypes(inIdx.size(), n2io::PersistentId{}, alloc);
        for (std::size_t i = 0; i < inIdx.size(); ++i) {
            const std::uint16_t gi = inIdx[i];
            const auto nm = reader.getShaderInputName(gi);
            inNames[i].assign(nm.data(), nm.size());
            const std::uint16_t ti = reader.getShaderInputTextureMapTypeIndex(gi);
            inTypes[i] = ti < tmtPid.size() ? tmtPid[ti] : n2io::PersistentId{};
        }
        const auto pIdx = reader.getShaderParameterIndices(g);
        auto pNames = impl::makeVec<impl::String>(alloc);
        pNames.resize(pIdx.size());
        pma::Vector<float> pVals(pIdx.size(), float{}, alloc);
        for (std::size_t i = 0; i < pIdx.size(); ++i) {
            const std::uint16_t gi = pIdx[i];
            const auto nm = reader.getShaderParameterName(gi);
            pNames[i].assign(nm.data(), nm.size());
            pVals[i] = reader.getShaderParameterValue(gi);
        }

        if (!fragment.shaders().inputs()[g].resize(static_cast<n2io::LengthType>(inNames.size()))) {
            return passRefused("rdfShaderToDNA3", "shaping a shader's inputs");
        }
        for (std::size_t i = 0; i < inNames.size(); ++i) {
            {
                auto row = fragment.shaders().inputs()[g][static_cast<std::uint32_t>(i)];
                row.textureMapTypeId() = inTypes[i];
                // RDF has no UV-set notion: an input samples no set.
                row.uvSetId() = n2io::PersistentId{};
            }
            auto row = fragment.shaders().inputs()[g][static_cast<std::uint32_t>(i)];
            if (!writeStringToBuffer(row.name(), inNames[i].data(), inNames[i].size())) {
                return passRefused("rdfShaderToDNA3", "authoring a shader input's name");
            }
        }
        if (!fragment.shaders().parameters()[g].resize(static_cast<n2io::LengthType>(pNames.size()))) {
            return passRefused("rdfShaderToDNA3", "shaping a shader's parameters");
        }
        for (std::size_t i = 0; i < pNames.size(); ++i) {
            {
                auto row = fragment.shaders().parameters()[g][static_cast<std::uint32_t>(i)];
                row.value() = pVals[i];
            }
            auto row = fragment.shaders().parameters()[g][static_cast<std::uint32_t>(i)];
            if (!writeStringToBuffer(row.name(), pNames[i].data(), pNames[i].size())) {
                return passRefused("rdfShaderToDNA3", "authoring a shader parameter's name");
            }
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool rdfAnimatedMapToDNA3(const rdf::RigDefinitionReader& reader,
                          dna3::Fragment& fragment,
                          Report& report,
                          const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const dna3::Fragment& cfrag = fragment;
    const std::uint16_t numLODs = reader.getLODCount();
    const std::uint16_t kNoLODChunk = numLODs;
    const std::uint16_t numRecords = reader.getAnimatedMapCount();
    bindAnimatedMapsByName(fragment, report, alloc);

    const auto tmPid = gatherSingletonPids([&]() { return cfrag.textureMaps(); }, alloc);
    const auto tmskPid = gatherSingletonPids([&]() { return cfrag.textureMasks(); }, alloc);

    struct Record {
        bool wellFormed;
        bool activated;
    };
    pma::Vector<Record> records(numRecords, Record{false, false}, alloc);
    std::uint32_t malformed = 0u;
    std::size_t firstMalformed = 0u;
    std::uint32_t maskless = 0u;
    std::size_t firstMaskless = 0u;
    for (std::uint16_t g = 0; g < numRecords; ++g) {
        const auto masks = reader.getAnimatedMapTextureMaskIndices(g);
        bool wellFormed = reader.getAnimatedMapTextureMapIndex(g) < tmPid.size();
        for (std::size_t k = 0; k < masks.size() && wellFormed; ++k) {
            wellFormed = masks[k] < tmskPid.size();
        }
        records[g].wellFormed = wellFormed;
        if (!wellFormed) {
            firstMalformed = malformed == 0u ? g : firstMalformed;
            ++malformed;
        } else if (masks.size() == 0u) {
            firstMaskless = maskless == 0u ? g : firstMaskless;
            ++maskless;
        }
    }

    struct Pair {
        AnimatedMapBinding binding;
        std::uint16_t textureMap;
        std::uint16_t mask;
    };
    struct Activation {
        n2io::PersistentId control;
        std::uint32_t pair;
    };
    auto pairs = impl::makeVec<Pair>(alloc);
    auto pairOf = impl::makeHashed<impl::Map<AnimatedMapBinding, std::uint32_t, AnimatedMapBindingHash>>(alloc);
    auto controlsOfPair = impl::makeVec<pma::Vector<n2io::PersistentId>>(alloc);
    auto activations = impl::makeVec<Activation>(alloc);
    std::uint32_t repeated = 0u;
    std::uint32_t repeatedTextures = 0u;
    auto texturesOfPhase = impl::makeVec<std::uint16_t>(alloc);
    const PhaseImport phaseRef{reader, cfrag, alloc};
    for (std::uint16_t e = 0; e < phaseRef.numExpressions(); ++e) {
        const std::uint16_t spelled = phaseRef.numSpelledPhases(e);
        for (std::uint16_t p = 0; p < spelled; ++p) {
            const std::uint16_t x = phaseRef.recordOf(e, p);
            const auto maps = reader.getExpressionAnimatedMapIndices(x);
            if (maps.size() == 0u) {
                continue;
            }
            const auto control = phaseRef.drivingControl(x);
            impl::DroppedIndices pastTable;
            impl::DroppedIndices undriven;
            texturesOfPhase.clear();
            for (std::size_t k = 0; k < maps.size(); ++k) {
                const std::uint16_t g = maps[k];
                if (g >= numRecords) {
                    pastTable.add(k);
                    continue;
                }
                records[g].activated = true;
                if (control == n2io::PersistentId{}) {
                    undriven.add(k);
                    continue;
                }
                if (!records[g].wellFormed) {
                    continue;
                }
                const std::uint16_t ti = reader.getAnimatedMapTextureMapIndex(g);
                const auto masks = reader.getAnimatedMapTextureMaskIndices(g);
                if (std::find(texturesOfPhase.begin(), texturesOfPhase.end(), ti) != texturesOfPhase.end()) {
                    ++repeatedTextures;
                } else {
                    texturesOfPhase.push_back(ti);
                }
                for (std::size_t m = 0; m < masks.size(); ++m) {
                    const AnimatedMapBinding binding{tmPid[ti], tmskPid[masks[m]]};
                    const std::uint32_t index = static_cast<std::uint32_t>(pairs.size());
                    const auto found = pairOf.emplace(binding, index);
                    if (found.second) {
                        pairs.push_back(Pair{binding, ti, masks[m]});
                        controlsOfPair.push_back(impl::makeVec<n2io::PersistentId>(alloc));
                    }
                    auto& controls = controlsOfPair[found.first->second];
                    if (std::find(controls.begin(), controls.end(), control) != controls.end()) {
                        ++repeated;
                        continue;
                    }
                    controls.push_back(control);
                    activations.push_back(Activation{control, found.first->second});
                }
            }
            char subject[48];
            std::snprintf(subject,
                          sizeof(subject),
                          "expression %u phase %u",
                          static_cast<unsigned>(phaseRef.indexOfExpression(e)),
                          static_cast<unsigned>(p));
            impl::reportUnresolvedMembers(report, subject, "animated maps", pastTable, "");
            if (undriven.numIndices != 0u) {
                char note[224];
                std::snprintf(note,
                              sizeof(note),
                              "%s: animated maps %zu..%zu activate with no driving control (%zu); dropped",
                              subject,
                              undriven.first,
                              undriven.last,
                              undriven.numIndices);
                addNote(report, Report::Code::AnimatedMapActivationsWithoutDrivingControl, note);
            }
        }
    }
    std::uint32_t unactivated = 0u;
    std::size_t firstUnactivated = 0u;
    for (std::uint16_t g = 0; g < numRecords; ++g) {
        if (!records[g].activated) {
            firstUnactivated = unactivated == 0u ? g : firstUnactivated;
            ++unactivated;
        }
    }
    if (malformed != 0u) {
        char note[224];
        std::snprintf(note,
                      sizeof(note),
                      "animatedMaps: %u record(s) (first %zu) name a texture map or mask RDF does not hold; dropped",
                      static_cast<unsigned>(malformed),
                      firstMalformed);
        addNote(report, Report::Code::AnimatedMapRecordsNameNoTextureMapOrMask, note);
    }
    if (maskless != 0u) {
        char note[224];
        std::snprintf(note,
                      sizeof(note),
                      "animatedMaps: %u record(s) (first %zu) name no texture mask; a channel is a texture map with one mask, "
                      "so they activate none; dropped",
                      static_cast<unsigned>(maskless),
                      firstMaskless);
        addNote(report, Report::Code::AnimatedMapRecordsNameNoMask, note);
    }
    if (unactivated != 0u) {
        char note[224];
        std::snprintf(note,
                      sizeof(note),
                      "animatedMaps: %u record(s) (first %zu) no expression activates; a record is an activation, so they "
                      "author nothing; dropped",
                      static_cast<unsigned>(unactivated),
                      firstUnactivated);
        addNote(report, Report::Code::AnimatedMapRecordsUnactivated, note);
    }
    if (repeated != 0u) {
        char note[224];
        std::snprintf(note,
                      sizeof(note),
                      "animatedMaps: %u activation(s) repeat a (driving control, texture map, mask) triple already stated; "
                      "one row per activation; dropped",
                      static_cast<unsigned>(repeated));
        addNote(report, Report::Code::AnimatedMapActivationsRepeated, note);
    }
    if (repeatedTextures != 0u) {
        char note[224];
        std::snprintf(note,
                      sizeof(note),
                      "animatedMaps: %u record(s) repeat a texture map an earlier record of the same phase names; the export "
                      "writes one record per (phase, texture map)",
                      static_cast<unsigned>(repeatedTextures));
        addNote(report, Report::Code::AnimatedMapRecordsRepeatTextureMap, note);
    }

    // RDF's per-LOD listing indexes the companion DNA's channel table, which
    // this import does not author: it is read where it names every channel
    // the records spell (every channel is active there, RDF's view of a
    // paired channel too) and dropped where it names a subset.
    auto listedLods = impl::makeVec<n2io::UnitId>(alloc);
    std::uint16_t subsetLods = 0u;
    std::uint16_t firstSubsetLod = 0u;
    std::size_t firstSubsetListed = 0u;
    const std::size_t numChannels = pairs.size();
    {
        pma::Vector<std::uint8_t> seen(numChannels, std::uint8_t{0}, alloc);
        for (std::uint16_t L = 0; L < numLODs; ++L) {
            const auto idx = reader.getLODAnimatedMapChannelIndices(L);
            if (idx.size() == 0u) {
                continue;
            }
            std::fill(seen.begin(), seen.end(), std::uint8_t{0});
            std::size_t distinct = 0u;
            for (std::size_t i = 0; i < idx.size(); ++i) {
                if (idx[i] < numChannels && seen[idx[i]] == 0u) {
                    seen[idx[i]] = 1u;
                    ++distinct;
                }
            }
            if (distinct == numChannels) {
                listedLods.push_back(L);
                continue;
            }
            if (subsetLods == 0u) {
                firstSubsetLod = L;
                firstSubsetListed = idx.size();
            }
            ++subsetLods;
        }
    }
    if (subsetLods != 0u) {
        char note[288];
        std::snprintf(note,
                      sizeof(note),
                      "animatedMaps: RDF lists a subset of the channels at %u LOD(s) (LOD %u: %zu listed, %zu spelled); the "
                      "listing indexes the companion DNA's channel table, which this import does not author; dropped, and "
                      "the channels are listed at none of those LODs",
                      static_cast<unsigned>(subsetLods),
                      static_cast<unsigned>(firstSubsetLod),
                      firstSubsetListed,
                      numChannels);
        addNote(report, Report::Code::AnimatedMapChannelListingIndexesCompanionDNA, note);
    }
    if (activations.empty()) {
        return true;
    }

    const auto storedOfBinding = gatherAnimatedMapsByBinding(cfrag, alloc);
    const auto storedSlot = objectSlots(cfrag, dna3::objects::AnimatedMap, alloc);
    pma::Vector<n2io::PersistentId> channelPid(numChannels, n2io::PersistentId{}, alloc);
    pma::Vector<std::uint32_t> channelUnit(numChannels, 0u, alloc);
    auto authored = impl::makeVec<std::uint32_t>(alloc);
    for (std::uint32_t c = 0; c < numChannels; ++c) {
        const auto stored = storedOfBinding.find(pairs[c].binding);
        if (stored == storedOfBinding.end()) {
            authored.push_back(c);
            continue;
        }
        const auto placed = storedSlot.find(stored->second);
        if (placed == storedSlot.end()) {
            return passRefused("rdfAnimatedMapToDNA3", "placing a stored animated map");
        }
        channelPid[c] = stored->second;
        channelUnit[c] = placed->second.unit;
        if (!recordListing(fragment,
                           Format::RDF,
                           dna3::units::animatedMapIdTable,
                           placed->second.unit,
                           numLODs,
                           stored->second,
                           listedLods)) {
            return passRefused("rdfAnimatedMapToDNA3", "recording RDF's LOD listing of an animated map as its LOD set");
        }
    }
    if (!authored.empty()) {
        const std::uint32_t L = listedLods.empty() ? kNoLODChunk : listedLods.back();
        // The names read below at a texture map's and a mask's slot are
        // shaped to their ids first.
        const auto numTextureMaps = cfrag.textureMaps().ids().length();
        const auto numTextureMasks = cfrag.textureMasks().ids().length();
        if ((numTextureMaps != 0u && !fragment.textureMaps().names().resize(numTextureMaps)) ||
            (numTextureMasks != 0u && !fragment.textureMasks().names().resize(numTextureMasks))) {
            return passRefused("rdfAnimatedMapToDNA3", "shaping the texture map and mask names");
        }
        auto names = impl::makeVec<impl::String>(alloc);
        names.reserve(authored.size());
        for (std::size_t k = 0; k < authored.size(); ++k) {
            const Pair& pair = pairs[authored[k]];
            const auto textureName = cfrag.textureMaps().names()[pair.textureMap];
            const auto maskName = cfrag.textureMasks().names()[pair.mask];
            auto name = impl::makeString(alloc);
            restoredAnimatedMapName(textureName, maskName, [&name](const char* piece, std::size_t length) {
                name.append(piece, length);
            });
            names.push_back(std::move(name));
        }
        const n2io::LengthType base = cfrag.animatedMaps(L).ids().length();
        const n2io::LengthType total = static_cast<n2io::LengthType>(base + authored.size());
        if (!fragment.animatedMaps(L).ids().resize(total) || !fragment.animatedMaps(L).names().resize(total) ||
            !fragment.animatedMaps(L).textureMapIds().resize(total) || !fragment.animatedMaps(L).textureMaskIds().resize(total)) {
            return passRefused("rdfAnimatedMapToDNA3", "assigning the animated maps' ids");
        }
        for (std::size_t k = 0; k < authored.size(); ++k) {
            const n2io::LengthType slot = static_cast<n2io::LengthType>(base + k);
            const std::uint32_t c = authored[k];
            if (!writeStringToBuffer(fragment.animatedMaps(L).names()[slot], names[k].data(), names[k].size())) {
                return passRefused("rdfAnimatedMapToDNA3", "authoring an animated map's name");
            }
            fragment.animatedMaps(L).textureMapIds()[slot] = pairs[c].binding.textureMap;
            fragment.animatedMaps(L).textureMaskIds()[slot] = pairs[c].binding.mask;
            channelPid[c] = cfrag.animatedMaps(L).ids()[slot];
            channelUnit[c] = L;
        }
        for (std::size_t k = 0; k < authored.size(); ++k) {
            if (!recordListing(fragment,
                               Format::RDF,
                               dna3::units::animatedMapIdTable,
                               L,
                               numLODs,
                               channelPid[authored[k]],
                               listedLods)) {
                return passRefused("rdfAnimatedMapToDNA3", "recording RDF's LOD listing of an animated map as its LOD set");
            }
        }
    }

    // The stored rows of an activation's (control, channel) keep their band
    // - one row per interval; a pair with none takes the conditional
    // table's identity band, RDF's activation being the expression's value
    // itself.
    {
        struct StoredRow {
            dna3::AnimatedMapMapping row;
            std::uint32_t unit;
        };
        auto storedRows = impl::makeVec<StoredRow>(alloc);
        auto storedOfKey = impl::makeHashed<impl::Map<AnimatedMapRowKey, std::uint32_t, AnimatedMapRowKeyHash>>(alloc);
        auto firstOfPair = impl::makeHashed<impl::Map<AnimatedMapActivation, std::uint32_t, AnimatedMapActivationHash>>(alloc);
        auto dnaRows = impl::makeVec<AnimatedMapRowPlacement>(alloc);
        // Every chunk a walk reaches and every one an activation is placed at.
        const std::uint32_t chunkSpan = std::max<std::uint32_t>(chunkSpanOf(cfrag), numLODs + 1u);
        for (std::uint32_t L = chunkSpan; L-- > 0u;) {
            const auto rows = cfrag.animatedMapMappings(L).mappings();
            for (n2io::LengthType r = 0; r < rows.length(); ++r) {
                const dna3::AnimatedMapMapping row = rows[r];
                const auto key = animatedMapRowKeyOf(row);
                const auto index = static_cast<std::uint32_t>(storedRows.size());
                if (!storedOfKey.emplace(key, index).second) {
                    return passRefused("rdfAnimatedMapToDNA3",
                                       "merging onto stored animated map rows that repeat a (control, map, interval) row - "
                                       "dna3algo::validate's AnimatedMapActivationDuplicate");
                }
                firstOfPair.emplace(key.activation, index);
                storedRows.push_back(StoredRow{row, L});
                dnaRows.push_back(AnimatedMapRowPlacement{key, L});
            }
        }
        auto rdfRows = impl::makeVec<AnimatedMapRowPlacement>(alloc);
        rdfRows.reserve(activations.size());
        for (std::size_t a = 0; a < activations.size(); ++a) {
            const AnimatedMapActivation activation{activations[a].control, channelPid[activations[a].pair]};
            const auto stored = firstOfPair.find(activation);
            rdfRows.push_back(stored != firstOfPair.end()
                                  ? AnimatedMapRowPlacement{animatedMapRowKeyOf(storedRows[stored->second].row),
                                                            storedRows[stored->second].unit}
                                  : AnimatedMapRowPlacement{AnimatedMapRowKey{activation, impl::bitsOf(0.0f), impl::bitsOf(1.0f)},
                                                            channelUnit[activations[a].pair]});
        }
        const auto merged = mergeAnimatedMapRowOrder(rdfRows, dnaRows, alloc);
        if (!merged.consistent) {
            reportAnimatedMapRowOrderConflict(report);
        }
        auto rowsOfUnit = impl::makeVec<pma::Vector<dna3::AnimatedMapMapping>>(alloc);
        rowsOfUnit.resize(chunkSpan);
        for (std::size_t k = 0; k < merged.rows.size(); ++k) {
            // objectSlots names a stored map's lowest unit only while its unit type is declared at one unit version.
            if (merged.rows[k].unit >= rowsOfUnit.size()) {
                return passRefused("rdfAnimatedMapToDNA3", "placing an animated map row at a unit past the chunks it walks");
            }
            const auto stored = storedOfKey.find(merged.rows[k].key);
            if (stored != storedOfKey.end()) {
                rowsOfUnit[merged.rows[k].unit].push_back(storedRows[stored->second].row);
                continue;
            }
            dna3::AnimatedMapMapping row{};
            row.controlId = merged.rows[k].key.activation.control;
            row.animatedMapId = merged.rows[k].key.activation.channel;
            row.fromValue = 0.0f;
            row.toValue = 1.0f;
            row.slope = 1.0f;
            row.cut = 0.0f;
            rowsOfUnit[merged.rows[k].unit].push_back(row);
        }
        if (!writeAnimatedMapRows(fragment, rowsOfUnit)) {
            return passRefused("rdfAnimatedMapToDNA3", "shaping a unit's animated map rows");
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool rdfMeshShaderToDNA3(const rdf::RigDefinitionReader& reader,
                         dna3::Fragment& fragment,
                         const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numMeshes = reader.getMeshCount();
    if (numMeshes == 0u)
        return true;
    const auto meshPid = resolveMeshPidsByName(reader, fragment, alloc);
    const auto shaderPid = gatherSingletonPids([&]() { return asConst(fragment).shaders(); }, alloc);
    const auto meshChunk = objectChunks(asConst(fragment), dna3::objects::Mesh, alloc);
    const auto meshOf = [&meshPid](std::uint16_t g) { return g < meshPid.size() ? meshPid[g] : n2io::PersistentId{}; };
    // RDF keys an assignment by its mesh: no record order to keep.
    bool chunkOrdered = true;
    const auto recordsOfChunk = recordsByChunk(numMeshes, meshOf, meshChunk, chunkOrdered, alloc);

    N2IO_IGNORE_USELESS_CAST_PUSH
    for (std::size_t chunk = 0; chunk < recordsOfChunk.size(); ++chunk) {
        const auto& records = recordsOfChunk[chunk];
        if (records.empty()) {
            continue;
        }
        auto rows = fragment.meshShaderAssignments(static_cast<std::uint32_t>(chunk)).assignments();
        if (!rows.resize(static_cast<n2io::LengthType>(records.size()))) {
            return passRefused("rdfMeshShaderToDNA3", "shaping a chunk's mesh shader assignments");
        }
        for (std::size_t r = 0; r < records.size(); ++r) {
            dna3::MeshShaderAssignment row{};
            row.meshId = meshOf(records[r]);
            const std::uint16_t si = reader.getMeshShaderIndex(records[r]);
            row.shaderId = si < shaderPid.size() ? shaderPid[si] : n2io::PersistentId{};
            rows[static_cast<n2io::LengthType>(r)] = row;
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

dna3::SymmetrySide symmetrySideFromRDF(rdf::SymmetrySide s) {
    switch (s) {
    case rdf::SymmetrySide::Left:
        return dna3::SymmetrySide::Left;
    case rdf::SymmetrySide::Right:
        return dna3::SymmetrySide::Right;
    case rdf::SymmetrySide::Center:
        return dna3::SymmetrySide::Center;
    case rdf::SymmetrySide::Unspecified:
    case rdf::SymmetrySide::NoSymmetry:
    default:
        return dna3::SymmetrySide::NoSymmetry;
    }
}

rdf::SymmetrySide symmetrySideToRDF(dna3::SymmetrySide s) {
    switch (s) {
    case dna3::SymmetrySide::Left:
        return rdf::SymmetrySide::Left;
    case dna3::SymmetrySide::Right:
        return rdf::SymmetrySide::Right;
    case dna3::SymmetrySide::Center:
        return rdf::SymmetrySide::Center;
    case dna3::SymmetrySide::NoSymmetry:
    case dna3::SymmetrySide::Invalid:
    default:
        return rdf::SymmetrySide::NoSymmetry;
    }
}

bool rdfMeshSymmetryToDNA3(const rdf::RigDefinitionReader& reader,
                           dna3::Fragment& fragment,
                           const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numSymmetryMeshes = reader.getSymmetryMeshCount();
    if (numSymmetryMeshes == 0u)
        return true;
    const auto meshPid = resolveMeshPidsByName(reader, fragment, alloc);
    const auto meshChunk = objectChunks(asConst(fragment), dna3::objects::Mesh, alloc);
    const auto meshOf = [&](std::uint16_t g) -> n2io::PersistentId {
        const std::uint16_t mi = reader.getSymmetryMeshMeshIndex(g);
        return mi < meshPid.size() ? meshPid[mi] : n2io::PersistentId{};
    };
    bool chunkOrdered = true;
    const auto recordsOfChunk = recordsByChunk(numSymmetryMeshes, meshOf, meshChunk, chunkOrdered, alloc);
    if (!chunkOrdered) {
        recordRecordOrder(fragment, objects::RDFSymmetryMesh, numSymmetryMeshes, meshOf, alloc);
    }

    for (std::size_t at = 0; at < recordsOfChunk.size(); ++at) {
        const auto& records = recordsOfChunk[at];
        if (records.empty()) {
            continue;
        }
        const auto chunk = static_cast<std::uint32_t>(at);
        if (!fragment.meshSymmetries(chunk).symmetries().resize(static_cast<n2io::LengthType>(records.size()))) {
            return passRefused("rdfMeshSymmetryToDNA3", "shaping a chunk's mesh symmetries");
        }
        for (std::size_t r = 0; r < records.size(); ++r) {
            const std::uint16_t g = records[r];
            const auto slot = static_cast<n2io::LengthType>(r);
            {
                auto row = fragment.meshSymmetries(chunk).symmetries()[slot];
                row.meshId() = meshOf(g);
            }
            {
                auto row = fragment.meshSymmetries(chunk).symmetries()[slot];
                const auto vm = reader.getSymmetryMeshVertexMappings(g);
                auto vp = row.vertexPairings();
                if (!vp.resize(static_cast<n2io::LengthType>(vm.size()))) {
                    return passRefused("rdfMeshSymmetryToDNA3", "shaping a mesh symmetry's vertex pairings");
                }
                for (std::size_t k = 0; k < vm.size(); ++k)
                    vp[static_cast<std::uint32_t>(k)] = vm[k];
            }
            {
                auto row = fragment.meshSymmetries(chunk).symmetries()[slot];
                const auto vs = reader.getSymmetryMeshVertexSides(g);
                auto sides = row.vertexSides();
                // No side stated: the sides alone are left absent, the
                // pairings stay.
                const auto propagation = vs.size() == 0u ? n2io::Propagation::Off : n2io::Propagation::On;
                if (!sides.resize(static_cast<n2io::LengthType>(vs.size()), propagation)) {
                    return passRefused("rdfMeshSymmetryToDNA3", "shaping a mesh symmetry's vertex sides");
                }
                for (std::size_t k = 0; k < vs.size(); ++k)
                    sides[static_cast<std::uint32_t>(k)] = symmetrySideFromRDF(vs[k]);
            }
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool rdfJointSymmetryToDNA3(const rdf::RigDefinitionReader& reader,
                            dna3::Fragment& fragment,
                            const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const auto mappings = reader.getSymmetryJointMappings();
    const auto sidesArr = reader.getSymmetryJointSides();
    if (mappings.size() == 0u && sidesArr.size() == 0u)
        return true;
    const auto jointPid = resolveExistingPids(
        asConst(fragment),
        Format::RDF,
        dna3::objects::Joint,
        [&](std::uint32_t L) { return asConst(fragment).joints(L); },
        reader.getJointCount(),
        [&](std::uint16_t i) { return reader.getJointName(i); },
        alloc);
    // RDF index of each paired joint - the same name-first pairing the mirror
    // targets resolve through. Ordinals coincide with RDF indices only on a
    // fresh import; a merge onto DNA-authored joints pairs by name.
    auto rdfIndexOfLo = impl::makeHashed<impl::KeyIndexMap>(alloc);
    rdfIndexOfLo.reserve(jointPid.size());
    for (std::size_t g = 0; g < jointPid.size(); ++g) {
        const std::uint32_t index = static_cast<std::uint32_t>(g);
        rdfIndexOfLo.emplace(jointPid[g].lo, index);
    }

    for (n2io::UnitId chunk = 0u; chunk < chunkSpanOf(asConst(fragment)); ++chunk) {
        // Snapshot resolved data first, then resize + fill each column in isolation
        // (holding two same-unit buffers across each other's resize reads stale memory / crashes).
        auto ownerVec = impl::makeVec<n2io::PersistentId>(alloc);
        auto mirrorVec = impl::makeVec<n2io::PersistentId>(alloc);
        auto sideVec = impl::makeVec<dna3::SymmetrySide>(alloc);
        {
            const auto ids = asConst(fragment).joints(chunk).ids();
            const std::uint32_t n = static_cast<std::uint32_t>(ids.length());
            if (n == 0u)
                continue;
            ownerVec.resize(n);
            mirrorVec.resize(n);
            sideVec.resize(n);
            for (std::uint32_t i = 0; i < n; ++i) {
                ownerVec[i] = ids[i];
                mirrorVec[i] = ids[i];
                sideVec[i] = dna3::SymmetrySide::NoSymmetry;
                const auto rit = rdfIndexOfLo.find(ids[i].lo);
                if (rit == rdfIndexOfLo.end())
                    continue;
                const std::uint16_t g = static_cast<std::uint16_t>(rit->second);
                const std::uint16_t mi = (g < mappings.size()) ? mappings[g] : g;
                if (mi < jointPid.size())
                    mirrorVec[i] = jointPid[mi];
                if (g < sidesArr.size())
                    sideVec[i] = symmetrySideFromRDF(sidesArr[g]);
            }
        }
        {
            auto owners = fragment.jointSymmetries(chunk).jointIds();
            if (!owners.resize(static_cast<n2io::LengthType>(ownerVec.size()))) {
                return passRefused("rdfJointSymmetryToDNA3", "shaping a chunk's joint symmetry owners");
            }
            for (std::size_t i = 0; i < ownerVec.size(); ++i)
                owners[static_cast<std::uint32_t>(i)] = ownerVec[i];
        }
        {
            auto mirror = fragment.jointSymmetries(chunk).mirrorJointIds();
            if (!mirror.resize(static_cast<n2io::LengthType>(mirrorVec.size()))) {
                return passRefused("rdfJointSymmetryToDNA3", "shaping a chunk's joint symmetry mirrors");
            }
            for (std::size_t i = 0; i < mirrorVec.size(); ++i)
                mirror[static_cast<std::uint32_t>(i)] = mirrorVec[i];
        }
        {
            auto sides = fragment.jointSymmetries(chunk).sides();
            if (!sides.resize(static_cast<n2io::LengthType>(sideVec.size()))) {
                return passRefused("rdfJointSymmetryToDNA3", "shaping a chunk's joint symmetry sides");
            }
            for (std::size_t i = 0; i < sideVec.size(); ++i)
                sides[static_cast<std::uint32_t>(i)] = sideVec[i];
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool rdfSkinTransferToDNA3(const rdf::RigDefinitionReader& reader,
                           dna3::Fragment& fragment,
                           const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numSkinTransfers = reader.getSkinTransferCount();
    if (numSkinTransfers == 0u)
        return true;
    const auto meshPid = resolveMeshPidsByName(reader, fragment, alloc);
    const auto jointPid = resolveExistingPids(
        asConst(fragment),
        Format::RDF,
        dna3::objects::Joint,
        [&](std::uint32_t L) { return asConst(fragment).joints(L); },
        reader.getJointCount(),
        [&](std::uint16_t i) { return reader.getJointName(i); },
        alloc);
    auto resolveMesh = [&](std::uint16_t i) { return i < meshPid.size() ? meshPid[i] : n2io::PersistentId{}; };
    auto resolveJoint = [&](std::uint16_t i) { return i < jointPid.size() ? jointPid[i] : n2io::PersistentId{}; };

    const auto meshChunk = objectChunks(asConst(fragment), dna3::objects::Mesh, alloc);
    bool chunkOrdered = true;
    const auto meshOf = [&](std::uint16_t g) { return resolveMesh(reader.getSkinTransferGeometryMeshIndex(g)); };
    const auto recordsOfChunk = recordsByChunk(numSkinTransfers, meshOf, meshChunk, chunkOrdered, alloc);
    if (!chunkOrdered) {
        recordRecordOrder(fragment, objects::RDFSkinTransfer, numSkinTransfers, meshOf, alloc);
    }

    for (std::size_t at = 0; at < recordsOfChunk.size(); ++at) {
        const auto& records = recordsOfChunk[at];
        if (records.empty()) {
            continue;
        }
        const auto chunk = static_cast<std::uint32_t>(at);
        if (!fragment.skinTransfers(chunk).transfers().resize(static_cast<n2io::LengthType>(records.size()))) {
            return passRefused("rdfSkinTransferToDNA3", "shaping a chunk's skin transfers");
        }
        for (std::size_t r = 0; r < records.size(); ++r) {
            const std::uint16_t g = records[r];
            const auto slot = static_cast<n2io::LengthType>(r);
            {
                auto row = fragment.skinTransfers(chunk).transfers()[slot];
                row.meshId() = meshOf(g);
                row.targetMeshId() = resolveMesh(reader.getSkinTransferTargetMeshIndex(g));
                row.sourceMeshId() = resolveMesh(reader.getSkinTransferSourceMeshIndex(g));
            }
            const std::uint16_t numMaps = reader.getSkinTransferMappingCount(g);
            {
                auto row = fragment.skinTransfers(chunk).transfers()[slot];
                if (!row.mappings().resize(numMaps)) {
                    return passRefused("rdfSkinTransferToDNA3", "shaping a skin transfer's mappings");
                }
            }
            for (std::uint16_t m = 0; m < numMaps; ++m) {
                {
                    auto row = fragment.skinTransfers(chunk).transfers()[slot];
                    auto mp = row.mappings()[m];
                    mp.targetJointId() = resolveJoint(reader.getSkinTransferTargetJointIndex(g, m));
                }
                {
                    auto row = fragment.skinTransfers(chunk).transfers()[slot];
                    auto mp = row.mappings()[m];
                    const auto src = reader.getSkinTransferSourceJointIndices(g, m);
                    auto sj = mp.sourceJointIds();
                    if (!sj.resize(static_cast<n2io::LengthType>(src.size()))) {
                        return passRefused("rdfSkinTransferToDNA3", "shaping a skin transfer mapping's source joints");
                    }
                    for (std::size_t k = 0; k < src.size(); ++k)
                        sj[static_cast<std::uint32_t>(k)] = resolveJoint(src[k]);
                }
            }
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool rdfMixRegionToDNA3(const rdf::RigDefinitionReader& reader,
                        dna3::Fragment& fragment,
                        Report& report,
                        const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numMixRegions = reader.getMixRegionCount();
    if (numMixRegions == 0u)
        return true;
    const auto jointPid = resolveExistingPids(
        asConst(fragment),
        Format::RDF,
        dna3::objects::Joint,
        [&](std::uint32_t L) { return asConst(fragment).joints(L); },
        reader.getJointCount(),
        [&](std::uint16_t i) { return reader.getJointName(i); },
        alloc);
    const auto splitMapPid = gatherSingletonPids([&]() { return asConst(fragment).splitMaps(); }, alloc);

    // RDF carries a single unnamed region-affiliation partitioning: one
    // default set every region of this import points at. The set appends
    // behind the sets an earlier importer left and the regions behind its
    // regions at chunk 0 (a RAF import authors its own), as the other
    // shared kinds do.
    n2io::PersistentId defaultSet;
    {
        const auto setBase = asConst(fragment).mixRegionSets().ids().length();
        if (!fragment.mixRegionSets().ids().resize(setBase + 1u) || !fragment.mixRegionSets().names().resize(setBase + 1u)) {
            return passRefused("rdfMixRegionToDNA3", "assigning the mix region set's id");
        }
        defaultSet = asConst(fragment).mixRegionSets().ids()[setBase];
    }

    const auto base = asConst(fragment).mixRegions(0).ids().length();
    const auto total = static_cast<n2io::LengthType>(base + numMixRegions);
    if (!fragment.mixRegions(0).ids().resize(total) || !fragment.mixRegions(0).names().resize(total) ||
        !fragment.mixRegions(0).jointIds().resize(total) || !fragment.mixRegions(0).jointWeights().resize(total) ||
        !fragment.mixRegions(0).splitMapIds().resize(total) || !fragment.mixRegions(0).mixRegionSetIds().resize(total)) {
        return passRefused("rdfMixRegionToDNA3", "assigning the mix region ids");
    }
    {
        // RDF's enumeration: its set, and its regions in file order.
        auto setOrder = impl::makeVec<n2io::PersistentId>(alloc);
        setOrder.push_back(defaultSet);
        recordFormatOrder(fragment, Format::RDF, dna3::objects::MixRegionSet, setOrder);
    }
    auto mr = fragment.mixRegions(0);
    auto names = mr.names();
    auto jointIds = mr.jointIds();
    auto jointWeights = mr.jointWeights();
    auto splitMapIds = mr.splitMapIds();
    auto mixRegionSetIds = mr.mixRegionSetIds();
    for (std::uint16_t g = 0; g < numMixRegions; ++g) {
        const n2io::LengthType row = base + g;
        mixRegionSetIds[row] = defaultSet;
        const auto nm = reader.getMixRegionName(g);
        if (!writeStringToBuffer(names[row], nm.data(), nm.size())) {
            return passRefused("rdfMixRegionToDNA3", "authoring a mix region's name");
        }

        const auto ji = reader.getMixRegionJointIndices(g);
        const auto jw = reader.getMixRegionJointWeights(g);
        const std::size_t pairs = pairsBothListsState("mixRegion",
                                                      g,
                                                      "joints",
                                                      ji.size(),
                                                      "joint weights",
                                                      jw.size(),
                                                      Report::Code::ParallelColumnsSizedApart,
                                                      report);
        auto jointAt = [&](std::size_t k) { return ji[k] < jointPid.size() ? jointPid[ji[k]] : n2io::PersistentId{}; };
        n2io::LengthType keptJoints = 0;
        impl::DroppedIndices droppedJoints;
        for (std::size_t k = 0; k < pairs; ++k) {
            if (jointAt(k) == n2io::PersistentId{}) {
                droppedJoints.add(k);
                continue;
            }
            ++keptJoints;
        }
        impl::reportUnresolvedMembers(report, "mixRegion", g, "joints", droppedJoints, " with their weights");
        {
            auto jrow = jointIds[row];
            if (!jrow.resize(keptJoints)) {
                return passRefused("rdfMixRegionToDNA3", "shaping a mix region's joints");
            }
            std::uint32_t written = 0;
            for (std::size_t k = 0; k < pairs; ++k) {
                const auto pid = jointAt(k);
                if (!(pid == n2io::PersistentId{})) {
                    jrow[written] = pid;
                    ++written;
                }
            }
        }
        {
            // jointWeights is ParallelTo<JointIds>: jrow's resize sized this
            // row.
            auto wrow = jointWeights[row];
            std::uint32_t written = 0;
            for (std::size_t k = 0; k < pairs; ++k) {
                if (!(jointAt(k) == n2io::PersistentId{})) {
                    wrow[written] = jw[k];
                    ++written;
                }
            }
        }

        const auto sm = reader.getMixRegionSplitMapIndices(g);
        auto splitMapAt = [&](std::size_t k) { return sm[k] < splitMapPid.size() ? splitMapPid[sm[k]] : n2io::PersistentId{}; };
        n2io::LengthType keptSplitMaps = 0;
        impl::DroppedIndices droppedSplitMaps;
        for (std::size_t k = 0; k < sm.size(); ++k) {
            if (splitMapAt(k) == n2io::PersistentId{}) {
                droppedSplitMaps.add(k);
                continue;
            }
            ++keptSplitMaps;
        }
        impl::reportUnresolvedMembers(report, "mixRegion", g, "split maps", droppedSplitMaps, "");
        {
            auto srow = splitMapIds[row];
            if (!srow.resize(keptSplitMaps)) {
                return passRefused("rdfMixRegionToDNA3", "shaping a mix region's split maps");
            }
            std::uint32_t written = 0;
            for (std::size_t k = 0; k < sm.size(); ++k) {
                const auto pid = splitMapAt(k);
                if (!(pid == n2io::PersistentId{})) {
                    srow[written] = pid;
                    ++written;
                }
            }
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

namespace {

// The regions are stored per phase, and the export lists a phased
// expression's own record with its phases' regions - a phase's ascending,
// each once in first-listing order - where RDF reads that record's regions
// and with none otherwise: an own record listing anything else loses its
// list - one Loss entry.
void reportDroppedMainRegionLists(const rdf::RigDefinitionReader& reader,
                                  const dna3::Fragment& fragment,
                                  Report& report,
                                  const pma::PolyAllocator<char>& alloc) {
    const PhaseImport phaseRef{reader, fragment, alloc};
    const auto regionPid = readFormatOrder(fragment, Format::RDF, kRegionKind.kind, alloc);
    const auto ids = fragment.expressions().ids();
    const std::uint16_t numExpressions = phaseRef.numExpressions();
    const auto ownRecordRead = phasedOwnRecordsRDFReadsRegionsOf(fragment, alloc);
    for (std::uint16_t g = 0; g < numExpressions && g < ids.length(); ++g) {
        const std::uint16_t x = phaseRef.indexOfExpression(g);
        if (phaseRef.recordOf(g, 0u) == x) {
            continue;
        }
        auto exported = impl::makeVec<std::uint16_t>(alloc);
        const bool read = g < ownRecordRead.size() && ownRecordRead[g] != 0u;
        if (read) {
            auto held = impl::makeVec<std::uint16_t>(alloc);
            const std::uint16_t spelled = phaseRef.numSpelledPhases(g);
            for (std::uint16_t k = 0; k < spelled; ++k) {
                const auto listed = reader.getExpressionRegionIndices(phaseRef.recordOf(g, k));
                held.clear();
                for (std::size_t i = 0; i < listed.size(); ++i) {
                    if (listed[i] < regionPid.size() && !(regionPid[listed[i]] == n2io::PersistentId{})) {
                        held.push_back(listed[i]);
                    }
                }
                std::sort(held.begin(), held.end());
                for (const std::uint16_t index : held) {
                    if (std::find(exported.begin(), exported.end(), index) == exported.end()) {
                        exported.push_back(index);
                    }
                }
            }
        }
        const auto own = reader.getExpressionRegionIndices(x);
        if (own.size() == exported.size() && std::equal(own.begin(), own.end(), exported.begin())) {
            continue;
        }
        char note[224];
        if (read) {
            std::snprintf(note,
                          sizeof(note),
                          "expression %u: its own record lists %u region(s) and the export lists the %u its phase records "
                          "state for it; the record's own list is dropped",
                          static_cast<unsigned>(x),
                          static_cast<unsigned>(own.size()),
                          static_cast<unsigned>(exported.size()));
        } else {
            std::snprintf(note,
                          sizeof(note),
                          "expression %u: its own record lists %u region(s) and the export lists none on a record RDF reads "
                          "no regions of; the record's own list is dropped",
                          static_cast<unsigned>(x),
                          static_cast<unsigned>(own.size()));
        }
        addNote(report, Report::Code::ExpressionOwnRecordStatesWhatPhasesCarry, note);
    }
}

const char* rdfExpressionTypeName(rdf::ExpressionType type) {
    switch (type) {
    case rdf::ExpressionType::Main:
        return "Main";
    case rdf::ExpressionType::Split:
        return "Split";
    case rdf::ExpressionType::Complex:
        return "Complex";
    case rdf::ExpressionType::Target:
        return "Target";
    case rdf::ExpressionType::Corrective:
        return "Corrective";
    case rdf::ExpressionType::RBFPose:
        return "RBFPose";
    case rdf::ExpressionType::Unspecified:
    default:
        return "Unspecified";
    }
}

const char* rdfFunctionTypeName(rdf::ExpressionFunctionType type) {
    switch (type) {
    case rdf::ExpressionFunctionType::NoOperation:
        return "NoOperation";
    case rdf::ExpressionFunctionType::Split:
        return "Split";
    case rdf::ExpressionFunctionType::Subtract:
        return "Subtract";
    case rdf::ExpressionFunctionType::Sum:
        return "Sum";
    case rdf::ExpressionFunctionType::Phase:
        return "Phase";
    case rdf::ExpressionFunctionType::Unspecified:
    default:
        return "Unspecified";
    }
}

// The export derives an expression's type from the phases and definitions
// stored, and the function it writes for a Combine from that type and the
// Combine's inputs: an expression whose own record states another type, or a
// Subtract, Sum or Phase function the export does not write, loses what it
// states - one Loss entry. A Phase record kept as an expression of its own
// (sourced by a Phase record, by itself or by no record) is one, its source
// kept nowhere. A stated NoOperation is not derived again: it stores a
// Combine with no input, which the export writes as NoOperation.
void reportDroppedExpressionTypes(const rdf::RigDefinitionReader& reader,
                                  const dna3::Fragment& fragment,
                                  Report& report,
                                  const pma::PolyAllocator<char>& alloc) {
    const PhaseImport phaseRef{reader, fragment, alloc};
    const auto ids = fragment.expressions().ids();
    const auto lists = fragment.expressions().expressionPhaseIds();
    const auto phases = fragment.expressionPhases();
    const auto phaseIds = phases.ids();
    const auto functionTypes = phases.functionTypes();
    const auto inputPhaseIds = phases.inputPhaseIds();
    const auto multipliers = phases.multipliers();
    const std::uint16_t numExpressions = phaseRef.numExpressions();
    for (std::uint16_t g = 0; g < numExpressions && g < ids.length(); ++g) {
        const std::uint16_t x = phaseRef.indexOfExpression(g);
        const auto statedType = reader.getExpressionType(x);
        const auto derivedType = expressionTypeToRDF(fragment, ids[g]);
        const auto statedFunction = reader.getExpressionFunctionType(x);
        const auto slot = g < lists.length() && lists[g].length() != 0u ? phaseIds.slot(lists[g][0]) : n2io::kInvalidSlot;
        const bool combined =
            (statedFunction == rdf::ExpressionFunctionType::Subtract || statedFunction == rdf::ExpressionFunctionType::Sum ||
             statedFunction == rdf::ExpressionFunctionType::Phase) &&
            slot != n2io::kInvalidSlot && slot < functionTypes.length() &&
            functionTypes[slot] == dna3::ExpressionFunctionType::Combine;
        const auto derivedFunction =
            combined ? expressionFunctionTypeToRDF(functionTypes[slot],
                                                   entryAt(inputPhaseIds, slot, n2io::Buffer<const n2io::PersistentId>{}),
                                                   entryAt(multipliers, slot, n2io::Buffer<const float>{}),
                                                   derivedType)
                     : statedFunction;
        if (statedType == derivedType && statedFunction == derivedFunction) {
            continue;
        }
        char note[256];
        if (statedFunction == derivedFunction) {
            std::snprintf(note,
                          sizeof(note),
                          "expression %u: its record states the type %s and the export derives the type %s from the phases "
                          "and definitions stored; the stated one is dropped",
                          static_cast<unsigned>(x),
                          rdfExpressionTypeName(statedType),
                          rdfExpressionTypeName(derivedType));
        } else {
            std::snprintf(note,
                          sizeof(note),
                          "expression %u: its record states the type %s with a %s function and the export derives the type "
                          "%s with a %s function from the phases and definitions stored; the stated ones are dropped",
                          static_cast<unsigned>(x),
                          rdfExpressionTypeName(statedType),
                          rdfFunctionTypeName(statedFunction),
                          rdfExpressionTypeName(derivedType),
                          rdfFunctionTypeName(derivedFunction));
        }
        addNote(report, Report::Code::ExpressionStatedTypeNotDerived, note);
    }
}

// The import reads no per-LOD blend shape channel listing: it indexes the
// companion DNA's channel table, so a DNA-imported rig carries the listing
// on its channels already - an RDF naming other channels at a LOD than the
// export of the fragment lists there is one Loss entry, whatever the order
// and however often it names one - and a fragment without channel objects
// has nothing to carry it on - that listing is one Loss entry.
void reportDroppedBlendShapeChannelListings(const rdf::RigDefinitionReader& reader,
                                            const dna3::Fragment& fragment,
                                            Report& report,
                                            const pma::PolyAllocator<char>& alloc) {
    std::size_t listed = 0;
    std::uint16_t lods = 0;
    for (std::uint16_t L = 0; L < reader.getLODCount(); ++L) {
        const auto idx = reader.getLODBlendShapeChannelIndices(L);
        if (idx.size() != 0u) {
            listed += idx.size();
            ++lods;
        }
    }
    if (listed == 0u) {
        return;
    }
    char note[352];
    if (countAcrossLods([&](std::uint32_t L) { return fragment.blendShapeChannels(L); }, chunkSpanOf(fragment)) == 0u) {
        std::snprintf(note,
                      sizeof(note),
                      "blendShapeChannels: RDF lists %zu channel(s) over %u LOD(s); the listing indexes the companion DNA's "
                      "channel table, which this import does not author; dropped, and the export of the result lists none",
                      listed,
                      static_cast<unsigned>(lods));
        addNote(report, Report::Code::BlendShapeChannelListingIndexesCompanionDNA, note);
        return;
    }
    const auto held = rdfBlendShapeChannelListingOf(fragment, resolveNumLODs(fragment), report, alloc);
    const auto channelsOf = [&alloc](av::ConstArrayView<std::uint16_t> indices) {
        auto channels = impl::makeVec<std::uint16_t>(alloc);
        channels.assign(indices.begin(), indices.end());
        std::sort(channels.begin(), channels.end());
        channels.erase(std::unique(channels.begin(), channels.end()), channels.end());
        return channels;
    };
    const std::size_t span = std::max<std::size_t>(reader.getLODCount(), held.size());
    std::size_t differing = 0;
    std::size_t first = 0;
    std::size_t statedThere = 0;
    std::size_t heldThere = 0;
    for (std::size_t L = 0; L < span; ++L) {
        const auto stated =
            channelsOf(L < reader.getLODCount() ? reader.getLODBlendShapeChannelIndices(static_cast<std::uint16_t>(L))
                                                : av::ConstArrayView<std::uint16_t>{});
        const auto own = channelsOf(L < held.size() ? av::ConstArrayView<std::uint16_t>{held[L].data(), held[L].size()}
                                                    : av::ConstArrayView<std::uint16_t>{});
        if (stated == own) {
            continue;
        }
        if (differing == 0u) {
            first = L;
            statedThere = stated.size();
            heldThere = own.size();
        }
        ++differing;
    }
    if (differing == 0u) {
        return;
    }
    std::snprintf(note,
                  sizeof(note),
                  "blendShapeChannels: RDF lists %zu channel(s) over %u LOD(s) and the fragment's channels are listed "
                  "otherwise at %zu LOD(s), LOD %zu the first (RDF %zu, the fragment %zu); the import reads no listing: RDF's "
                  "is dropped, and the export of the result lists the fragment's",
                  listed,
                  static_cast<unsigned>(lods),
                  differing,
                  first,
                  statedThere,
                  heldThere);
    addNote(report, Report::Code::BlendShapeChannelListingOtherThanRig, note);
}

// RDF's listing of its PSD nets for what an output expression states of
// them: a LOD past the last one listing a net leaves it listed short, and
// a net no LOD lists has no listing to fall short.
class ListedNets {
public:
    using Object = std::uint16_t;

    explicit ListedNets(const pma::Vector<pma::Vector<n2io::UnitId>>& listings) :
        listings_{&listings} {
    }

    std::uint32_t shortAt(std::uint16_t net, std::uint32_t lod) const {
        const auto& listing = (*listings_)[net];
        return !listing.empty() && lod > listing.back() ? net : impl::kNoIndex;
    }

    const pma::Vector<n2io::UnitId>& listingOf(std::uint32_t net) const {
        return (*listings_)[net];
    }

private:
    const pma::Vector<pma::Vector<n2io::UnitId>>* listings_;
};

// RDF states where a PSD net's corrective acts twice: in the net's LOD
// listing and in the meshes its output expression deforms by joints, each
// listed at one LOD. The mesh lists are those of the phase the net's output
// is, the ones the import stores under it: a phase record's own, a main's
// first phase's. No reference of the image states the pair, so
// dna3algo::validate has nothing to report of it.
void reportPSDNetsListedShort(const rdf::RigDefinitionReader& reader,
                              const dna3::Fragment& fragment,
                              Report& report,
                              const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numLODs = reader.getLODCount();
    const std::uint16_t numNets = reader.getPSDNetCount();
    const std::uint16_t numMeshes = reader.getMeshCount();
    const std::uint16_t numRecords = reader.getExpressionCount();
    // Read for its record tables alone, which the RDF gives.
    const PhaseImport records{reader, fragment, alloc};
    const auto netListings =
        rdfListings(numLODs, numNets, [&reader](std::uint16_t lod) { return reader.getLODPSDNetIndices(lod); }, alloc);
    const auto meshListings =
        rdfListings(numLODs, numMeshes, [&reader](std::uint16_t lod) { return reader.getLODMeshIndices(lod); }, alloc);
    ListedNets nets{netListings};
    impl::ListedShort<ListedNets> deforming{&nets, alloc};
    for (std::uint16_t g = 0; g < numNets; ++g) {
        const std::uint16_t record = reader.getPSDNetOutputExpressionIndex(g);
        if (record >= numRecords) {
            continue;
        }
        const std::uint16_t output = records.recordOf(records.expressionOf(record), records.phaseOf(record));
        const auto meshes = reader.getExpressionMeshIndices(output);
        const auto types = reader.getExpressionMeshDeformationTypes(output);
        for (std::size_t k = 0; k < meshes.size() && k < types.size(); ++k) {
            const bool byJoints =
                types[k] == rdf::DeformationType::JointsOnly || types[k] == rdf::DeformationType::JointsAndBlendShapes;
            // meshListingGate has passed: a mesh is listed at one LOD at most.
            if (byJoints && meshes[k] < numMeshes && !meshListings[meshes[k]].empty()) {
                deforming.add(g, meshListings[meshes[k]].back());
            }
        }
    }
    char reach[64] = "";
    const std::uint32_t first = deforming.first();
    if (first != impl::kNoIndex) {
        std::snprintf(reach,
                      sizeof(reach),
                      "a mesh its expression %u deforms listed at",
                      static_cast<unsigned>(reader.getPSDNetOutputExpressionIndex(static_cast<std::uint16_t>(first))));
    }
    deforming.reportTallied(report,
                            Report::Code::PSDNetListingShortOfDeformedMesh,
                            "psdNets: malformed RDF",
                            "",
                            "net",
                            "are listed short of a mesh their output expression deforms by joints",
                            reach,
                            "both kept as stated",
                            nullptr,
                            [&reader](std::uint16_t net) { return reader.getPSDNetName(net); });
}

// Record RDF's enumeration order of the types both formats can assign that
// no pass records at pairing or assignment time: the joints, and the RBF
// poses and solvers as `rbf` holds them.
void recordRDFFormatOrder(const rdf::RigDefinitionReader& reader,
                          const StoredRBFObjects& rbf,
                          dna3::Fragment& fragment,
                          const pma::PolyAllocator<char>& alloc) {
    const dna3::Fragment& cfrag = fragment;

    {
        const auto ordered = resolveExistingPids(
            cfrag,
            Format::RDF,
            dna3::objects::Joint,
            [&](std::uint32_t L) { return cfrag.joints(L); },
            reader.getJointCount(),
            [&](std::uint16_t i) { return reader.getJointName(i); },
            alloc);
        recordFormatOrder(fragment, Format::RDF, dna3::objects::Joint, ordered);
    }
    // Meshes, PSD nets and the GUI-to-Raw record: recorded at pairing / assignment
    // time by their passes (membership lives in the list).
    // Controls: recorded at assignment / pairing time by rdfControlToDNA3.
    // Animated maps: paired by binding, never enumerated (RDF has no map
    // objects; the export derives its records from the rows).
    recordFormatOrder(fragment, Format::RDF, dna3::objects::RBFPose, rbf.poses);
    recordFormatOrder(fragment, Format::RDF, dna3::objects::RBFSolver, rbf.solvers);
}

}  // namespace

// Judges, before any write, the driver rows an RDF solver's inputs author.
// A solver none of whose rows is on a joint - it lists no input, or each
// states no category or names no joint - gives no driver row, and the
// import refuses. A joint's rotation rows are one family: a solver listing
// a joint's rotation under both representations has no DNA3 shape, and the
// import refuses rather than keep the first input's family; the null id is
// not judged for its family (as its detached rows are on export).
static bool rdfSolverInputGate(const rdf::RigDefinitionReader& reader, const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numJoints = reader.getJointCount();
    // A stand-in id per RDF joint keeps the identity where the rig's joints
    // are not read.
    auto standIns = impl::makeVec<n2io::PersistentId>(alloc);
    for (std::uint16_t j = 0; j < numJoints; ++j) {
        standIns.push_back(n2io::PersistentId(0u, static_cast<std::uint64_t>(j) + 1u));
    }
    auto rowJoints = impl::makeVec<n2io::PersistentId>(alloc);
    auto rowAttributes = impl::makeVec<dna3::JointAttribute>(alloc);
    for (std::uint16_t g = 0; g < reader.getRBFSolverCount(); ++g) {
        const auto jn = reader.getRBFSolverInputJointIndices(g);
        const auto at = reader.getRBFSolverInputJointAttributes(g);
        const auto rp = reader.getRBFSolverInputJointAttributeRepresentations(g);
        rowJoints.clear();
        rowAttributes.clear();
        rdfSolverDriverRows(reader, g, standIns, rowJoints, rowAttributes);
        bool driven = false;
        for (std::size_t r = 0; r < rowJoints.size() && !driven; ++r) {
            driven = !(rowJoints[r] == n2io::PersistentId{});
        }
        if (!driven) {
            std::fprintf(stderr,
                         "importRDFBytes: RBF solver %u gives no driver row: none of its inputs states a category "
                         "of a joint the rig carries (%zu); the import refuses\n",
                         static_cast<unsigned>(g),
                         jn.size());
            return false;
        }
        for (std::size_t k = 0; k < jn.size() && k < at.size(); ++k) {
            if (at[k] != rdf::JointAttributeType::Rotation || jn[k] >= numJoints) {
                continue;
            }
            const auto family =
                rotationRepresentationFromRDF(k < rp.size() ? rp[k] : rdf::JointAttributeRepresentation::Unspecified);
            for (std::size_t e = 0; e < k; ++e) {
                if (jn[e] != jn[k] || e >= at.size() || at[e] != rdf::JointAttributeType::Rotation) {
                    continue;
                }
                const auto earlier =
                    rotationRepresentationFromRDF(e < rp.size() ? rp[e] : rdf::JointAttributeRepresentation::Unspecified);
                if (earlier != family) {
                    std::fprintf(stderr,
                                 "importRDFBytes: RBF solver %u lists joint %u's rotation as both Euler angles "
                                 "and a quaternion; the import refuses\n",
                                 static_cast<unsigned>(g),
                                 static_cast<unsigned>(jn[k]));
                    return false;
                }
            }
        }
    }
    return true;
}

// The merge of an RDF onto a rig holding an RBF pose or solver authors
// neither: false, reported, unless the RDF states of each paired solver and
// pose what the stored object states.
static bool rdfRBFPairsAgree(const rdf::RigDefinitionReader& reader,
                             const dna3::Fragment& fragment,
                             const StoredRBFObjects& paired,
                             Report& report,
                             const pma::PolyAllocator<char>& alloc) {
    const auto rawControls = rawControlOrderOf(fragment, Format::RDF, alloc);
    const PhaseImport phaseRef{reader, fragment, alloc};
    const auto joints = resolveExistingPids(
        fragment,
        Format::RDF,
        dna3::objects::Joint,
        [&](std::uint32_t L) { return fragment.joints(L); },
        reader.getJointCount(),
        [&](std::uint16_t i) { return reader.getJointName(i); },
        alloc);
    return rbfPairsAgree(
        "importRDFBytes",
        "RDF",
        fragment,
        paired,
        [&](std::uint16_t solver) { return reader.getRBFSolverName(solver); },
        [&](std::uint16_t solver, RBFSolverFacts& facts) { rdfRBFSolverFacts(reader, solver, paired.poses, joints, facts); },
        [&](std::uint16_t pose) { return reader.getRBFPoseName(pose); },
        [&](std::uint16_t pose, RBFPoseFacts& facts) { rdfRBFPoseFacts(reader, pose, rawControls, phaseRef, report, facts); },
        unnumberedObjects(fragment, Format::RDF, kBufferControlTypes, alloc),
        alloc);
}

// Refuses a mesh symmetry stating vertex sides of another length than its
// vertex mappings: a side belongs to the mapping at its position. One
// stating no side at all passes.
static bool rdfMeshSymmetryGate(const rdf::RigDefinitionReader& reader) {
    for (std::uint16_t g = 0; g < reader.getSymmetryMeshCount(); ++g) {
        const std::size_t mappings = reader.getSymmetryMeshVertexMappings(g).size();
        const std::size_t sides = reader.getSymmetryMeshVertexSides(g).size();
        if (sides != 0u && mappings != sides) {
            std::fprintf(stderr,
                         "importRDFBytes: malformed RDF - mesh symmetry %u lists %zu vertex mappings but %zu vertex sides; "
                         "the import refuses\n",
                         static_cast<unsigned>(g),
                         mappings,
                         sides);
            return false;
        }
    }
    return true;
}

namespace {

bool rdfBytesToDNA3Fragment(av::ConstArrayView<char> rdfBytes,
                            dna3::Fragment& fragment,
                            Report& report,
                            const ImportConfig* config,
                            pma::MemoryResource* memRes) {
    const pma::PolyAllocator<char> alloc{memRes};
    if (!conversionGated(fragment, "importRDFBytes", "import")) {
        return false;
    }
    if (!unitSpanGate("importRDFBytes", "import", fragment)) {
        return false;
    }
    const auto formatExtension = attachFormatExtension(fragment, memRes);
    // A populated fragment (e.g. a DNA rig imported first) is MERGED into:
    // shared anchors (joints, meshes, controls, animated maps, RBF poses) are authored once
    // by whichever importer runs first; the second reuses them and layers only its exclusive
    // subsystems. From empty, this authors the whole rig.
    const bool merge = fragment.unitIdSpan() != 0u;

    auto stream = pma::makeScoped<trio::MemoryStream>(memRes);
    stream->write(rdfBytes.data(), rdfBytes.size());
    stream->seek(0);
    auto reader = pma::makeScoped<rdf::RigDefinitionBinaryStreamReader>(stream.get(), memRes);
    reader->read();
    // The legacy reader reports a failed parse only through sc::Status;
    // unchecked, garbage bytes yield a silently-empty reader and a
    // "successful" import of a near-empty fragment.
    if (!sc::Status::isOk()) {
        std::fprintf(stderr, "importRDFBytes: RDF read failed - %s\n", sc::Status::get().message);
        return false;
    }
    const char* unknownConvention = rdfDescriptorConventionUnknown(*reader);
    if (unknownConvention != nullptr) {
        std::fprintf(stderr, "importRDFBytes: the RDF's %s names no known value; the import refuses\n", unknownConvention);
        return false;
    }
    if (!singleImportGate("importRDFBytes", "RDF", asConst(fragment), Format::RDF)) {
        return false;
    }
    if (merge &&
        !rewrittenSolverGate("importRDFBytes", "RDF", asConst(fragment), reader->getRBFSolverCount(), [&](std::uint16_t g) {
            return reader->getRBFSolverName(g);
        })) {
        return false;
    }
    // RBF poses and solvers are authored only when no importer has assigned
    // them yet - a first DNA import holds strictly richer rows (scales,
    // weights, hyperparameters); re-authoring would assign duplicate
    // identities.
    const n2io::UnitId unitIdSpan = unitIdSpanOf(fragment, reader->getLODCount());
    const bool rbfAuthored =
        countAcrossLods([&](std::uint32_t L) { return static_cast<const dna3::Fragment&>(fragment).rbfPoses(L); }, unitIdSpan) !=
            0u ||
        countAcrossLods([&](std::uint32_t L) { return static_cast<const dna3::Fragment&>(fragment).rbfSolvers(L); },
                        unitIdSpan) != 0u;
    const auto hierarchy = reader->getJointHierarchy();
    if (!definitionGate("importRDFBytes", reader->getLODCount(), reader->getJointCount(), [&](std::uint16_t g) {
            return rdfJointParent(hierarchy, g);
        })) {
        return false;
    }
    if (!rdfMeshSymmetryGate(*reader)) {
        return false;
    }
    if (!meshListingGate(
            "importRDFBytes",
            "RDF",
            "the import refuses",
            reader->getLODCount(),
            reader->getMeshCount(),
            [&](std::uint16_t lod) { return reader->getLODMeshIndices(lod); },
            [&](std::uint16_t mesh) { return reader->getMeshName(mesh); },
            alloc)) {
        return false;
    }

    // A refusal withdraws what this import appended, with the writes it
    // undoes once there are any.
    const std::size_t recorded = report.length();
    const auto withdraw = [&report, recorded]() {
        ReportAccess::withdrawFrom(report, recorded);
        return false;
    };
    StoredRBFObjects rbf{impl::makeVec<n2io::PersistentId>(alloc), impl::makeVec<n2io::PersistentId>(alloc)};
    if (merge) {
        // Merge lookups are read-only; the const view avoids auto-creating units.
        const dna3::Fragment& cfrag = fragment;

        // The fragment's data is expressed in the descriptor's conventions
        // and merge copies values verbatim, so a source in different
        // conventions cannot merge losslessly - convert it first. Unset
        // descriptor values (Invalid enums, zeroed signs) don't gate and are
        // adopted from the source; the sequence default is a convention and
        // does.
        {
            const auto desc = cfrag.descriptor();
            const auto rdfCs = reader->getCoordinateSystem();
            const tdm::coord_sys cs{axisDirFromRDF(rdfCs.xAxis), axisDirFromRDF(rdfCs.yAxis), axisDirFromRDF(rdfCs.zAxis)};
            const auto signs = desc.rotationSigns();
            const bool signsSet = rotationSignsAuthored(signs);
            const char* mismatch = nullptr;
            const char* advice = "convert one side first";
            if (desc.translationMeasure() != dna3::TranslationMeasure::Invalid &&
                desc.translationMeasure() != translationMeasureFromRDF(reader->getTranslationUnit())) {
                mismatch = "translationMeasure";
            } else if (desc.rotationMeasure() != dna3::RotationMeasure::Invalid &&
                       desc.rotationMeasure() != rotationMeasureFromRDF(reader->getRotationUnit())) {
                mismatch = "rotationMeasure";
            } else if (desc.coordinateSystem().valid<float>() && !(desc.coordinateSystem() == cs)) {
                mismatch = "coordinateSystem";
            } else if (desc.rotationSequence() != rotationSequenceFromRDF(reader->getRotationSequence())) {
                mismatch = "rotationSequence";
            } else if (signsSet && !(signs == rotationSignsFromRDF(reader->getRotationSign()))) {
                mismatch = "rotationSigns";
            } else if (desc.faceWindingOrder() != dna3::FaceWinding::Invalid &&
                       desc.faceWindingOrder() != faceWindingFromRDF(reader->getFaceWindingOrder())) {
                mismatch = "faceWindingOrder";
            } else if (!sameText(desc.databaseName(), reader->getDBName())) {
                // The database name is the rig's identity, the empty name included.
                mismatch = "databaseName";
                advice = "the files name two databases";
            }
            if (mismatch != nullptr) {
                std::fprintf(stderr,
                             "importRDFBytes: merge aborted - the RDF's %s disagrees with the "
                             "already-imported rig's descriptor; %s\n",
                             mismatch,
                             advice);
                return false;
            }
        }

        // Merge requires agreement on the LOD count and on shared anchor counts (joints,
        // GUI controls); a mismatch is a data error, not a mergeable difference. A
        // differing number of LODs would leave the first importer's chunks above the
        // second's number unpaired.
        const std::uint32_t stampedLods = cfrag.descriptor().numLODs();
        if (stampedLods != static_cast<std::uint32_t>(reader->getLODCount())) {
            std::fprintf(stderr,
                         "importRDFBytes: merge aborted - RDF carries %u LODs but the already-imported "
                         "rig declares %u%s; the pair is not a lossless match\n",
                         reader->getLODCount(),
                         stampedLods,
                         stampedLods == 0u ? " (descriptor never stamped - a merge cannot pair chunks without it)" : "");
            return false;
        }
        // Counted as RDF's lists number them.
        const auto existingJoints =
            static_cast<std::uint32_t>(numberedPids(cfrag, Format::RDF, dna3::objects::Joint, alloc).size());
        const auto existingGui =
            static_cast<std::uint32_t>(numberedPids(cfrag, Format::RDF, dna3::objects::GUIControl, alloc).size());
        if (existingJoints != reader->getJointCount() || existingGui != reader->getGUIControlCount()) {
            std::fprintf(stderr,
                         "importRDFBytes: merge aborted - RDF and the already-imported rig disagree on "
                         "shared anchors (joints %u vs %u, guiControls %u vs %u); the pair is not a lossless match\n",
                         reader->getJointCount(),
                         existingJoints,
                         reader->getGUIControlCount(),
                         existingGui);
            return false;
        }
        if (!jointParentsGate<Format::RDF>(
                "importRDFBytes",
                cfrag,
                reader->getJointCount(),
                [&](std::uint16_t g) { return reader->getJointName(g); },
                [&](std::uint16_t g) { return rdfJointParent(hierarchy, g); },
                alloc)) {
            return false;
        }
        if (!twistSwingPairingGate("importRDFBytes",
                                   "RDF",
                                   cfrag,
                                   Format::RDF,
                                   reader->getTwistCount(),
                                   reader->getSwingCount(),
                                   alloc)) {
            return false;
        }
        if (rbfAuthored && !rbfPairingGate<Format::RDF>(
                               "importRDFBytes",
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
    }
    if (!rdfSolverInputGate(*reader, alloc)) {
        return withdraw();
    }

    // One transaction from the first write: the fragment is captured here
    // and restored when a later pass refuses, so false means the fragment
    // is as it was (a restore that refuses says so, and the fragment must
    // be discarded).
    auto snapshot = pma::makeScoped<trio::MemoryStream>(memRes);
    if (fragment.save(snapshot.get()).status != dna3::Status::Ok) {
        passRefused("importRDFBytes", "capturing the fragment");
        return withdraw();
    }
    const auto restore = [&fragment, &snapshot, &withdraw]() {
        snapshot->seek(0);
        if (!fragment.load(snapshot.get()).supported()) {
            std::fprintf(stderr,
                         "importRDFBytes: reloading the capture refused after a pass did; the fragment is "
                         "unusable and must be discarded\n");
        }
        return withdraw();
    };
    if (!merge && !remapToDatabaseIdOf(fragment, reader->getDBName())) {
        passRefused("importRDFBytes", "remapping the empty fragment to the database id of the RDF's database name");
        return withdraw();
    }
    // The formats that authored earlier keep their numbering before this
    // import adds an object; RDF's source entry is the import's first fact.
    {
        const auto complexity = reader->getDBComplexity();
        if (!materializeIndexOrders(fragment, alloc)) {
            passRefused("importRDFBytes", "recording the numbering of the formats that authored earlier");
            return restore();
        }
        if (!recordFormatSource(fragment,
                                Format::RDF,
                                FormatSource{kRestoredRDFSourceField,
                                             kRestoredRDFSourceField,
                                             kRestoredRDFSourceField,
                                             impl::makeString(complexity.data(), complexity.size(), alloc)})) {
            passRefused("importRDFBytes", "recording RDF's source entry");
            return restore();
        }
    }
    if (!rdfDescriptorToDNA3(*reader, reader->getLODCount(), fragment, merge)) {
        return restore();
    }
    // RDF is authoritative for joints (names + visual metadata): enriches in place on merge, authors from scratch otherwise.
    if (!rdfJointToDNA3(*reader, fragment, alloc)) {
        return restore();
    }
    // RDF is authoritative for control values (gui/raw min/max/flags) + names; same merge behavior.
    if (!rdfControlToDNA3(*reader, fragment, report, alloc)) {
        return restore();
    }
    reportDroppedBlendShapeChannelListings(*reader, fragment, report, alloc);
    // No LOD converter on import: per-LOD SlotMap authoring carries LOD activation;
    // the declared descriptor numLODs (stamped above) is the only
    // format-level datum the reverse direction needs.
    // Meshes run in both modes, before the mesh-referencing passes.
    if (!rdfMeshToDNA3(*reader, fragment, report, alloc)) {
        return restore();
    }
    // Partitions, then splits.
    if (!rdfRegionToDNA3(*reader, fragment, alloc) || !rdfJointGroupToDNA3(*reader, fragment, alloc) ||
        !rdfSplitJointsToDNA3(*reader, fragment, alloc) || !rdfSplitMapToDNA3(*reader, fragment, report, alloc)) {
        return restore();
    }
    // Behavior math (expressions, PSD, twist/swing, RBF). RDF is authoritative for the
    // expression graph (DNA cannot represent it), so this layer authors in both modes;
    // DNA never authors these tables (its PSD rows are the PSD controls' nets alone).
    if (!rdfExpressionToDNA3(*reader, fragment, report, alloc) || !rdfExpressionRegionsToDNA3(*reader, fragment, report, alloc)) {
        return restore();
    }
    if (!rdfExpressionMeshDeformationToDNA3(*reader, fragment, report, alloc)) {
        return restore();
    }
    if (!rdfPSDDefinitionToDNA3(*reader, fragment, alloc)) {
        return restore();
    }
    // The PSD controls' nets run in both modes and record RDF's net
    // enumeration under RDF for export membership.
    if (!rdfPSDNetToDNA3(*reader, fragment, report, alloc)) {
        return restore();
    }
    // Judged with the export's type derivation, which reads the drivers the
    // nets pass sets.
    reportDroppedMainRegionLists(*reader, asConst(fragment), report, alloc);
    // Advanced solvers (twist/swing need joints; RBFPose needs expressions + raw controls;
    // RBFSolver needs joints + poses, so poses import before solvers).
    if (!rdfTwistToDNA3(*reader, fragment, report, alloc) || !rdfSwingToDNA3(*reader, fragment, report, alloc)) {
        return restore();
    }
    if (!rbfAuthored) {
        if (!rdfRBFPoseToDNA3(*reader, fragment, rbf.poses, report, alloc) ||
            !rdfRBFSolverToDNA3(*reader, fragment, rbf.poses, rbf.solvers, alloc)) {
            return restore();
        }
    } else if (!rdfRBFPairsAgree(*reader, asConst(fragment), rbf, report, alloc)) {
        return restore();
    }
    // Materials (textures before shaders/animated-map/mesh refs).
    if (!rdfTextureMapTypeToDNA3(*reader, fragment) || !rdfTextureMapToDNA3(*reader, fragment, alloc) ||
        !rdfTextureMaskToDNA3(*reader, fragment) || !rdfShaderToDNA3(*reader, fragment, alloc) ||
        !rdfAnimatedMapToDNA3(*reader, fragment, report, alloc)) {
        return restore();
    }
    if (!rdfMeshShaderToDNA3(*reader, fragment, alloc)) {
        return restore();
    }
    // Aux (need meshes/joints + splitMaps).
    if (!rdfJointSymmetryToDNA3(*reader, fragment, alloc) || !rdfMeshSymmetryToDNA3(*reader, fragment, alloc) ||
        !rdfSkinTransferToDNA3(*reader, fragment, alloc) || !rdfMixRegionToDNA3(*reader, fragment, report, alloc)) {
        return restore();
    }

    // Always record RDF's enumeration order for the types both formats can
    // assign.
    recordRDFFormatOrder(*reader, rbf, fragment, alloc);

    // Placement convergence: RDF has no per-control LOD data beyond its
    // PSD net listing (everything above authored the other controls in the
    // chunk active at every LOD), so re-derive owners from the consumers this import
    // just authored and move each control to its canonical chunk.
    if (!pruneFormatUnits(fragment, alloc)) {
        passRefused("importRDFBytes", "dropping what the conversion's units state as the fragment derives it");
        return restore();
    }
    const auto rehomed = impl::rehomeToCanonicalOwners(fragment, Format::RDF, alloc);
    if (rehomed.refused != 0u || !impl::reportApartGUIToRawEntries("importRDFBytes", rehomed)) {
        return restore();
    }
    impl::reportRaisedControls(report, asConst(fragment), rehomed, alloc);
    if (!impl::reportGUIToRawOrder(report,
                                   "RDF",
                                   impl::rdfGUIToRawList(*reader, alloc),
                                   impl::legacyGUIToRawListOf(asConst(fragment), Format::RDF, alloc),
                                   alloc)) {
        std::fprintf(stderr,
                     "importRDFBytes: the RDF's GUI-to-raw list states one GUI control's entries for one raw control "
                     "in two runs with only entries of controls of other units between them - the evaluator reads a run "
                     "as one interval group and the per-LOD units would join the two; refusing to convert\n");
        return restore();
    }
    // Driver joints RDF leaves unlisted gain the LODs their referrers are active at.
    const Format importer = Format::RDF;
    if (impl::authorDriverActivity(fragment, &importer, report, alloc) != impl::DriverVerdict::Applied) {
        return restore();
    }
    if (!pruneFormatUnits(fragment, alloc)) {
        passRefused("importRDFBytes", "dropping what the conversion's units state as the fragment derives it");
        return restore();
    }
    reportPSDNetsListedShort(*reader, asConst(fragment), report, alloc);
    reportDroppedExpressionTypes(*reader, asConst(fragment), report, alloc);
    if (!runImportPasses(fragment, config, report, memRes)) {
        return restore();
    }
    return true;
}

}  // namespace

bool importRDFBytes(av::ConstArrayView<char> rdfBytes,
                    dna3::Fragment* fragment,
                    Report* report,
                    const ImportConfig* config,
                    pma::MemoryResource* memRes) {
    if (fragment == nullptr) {
        std::fprintf(stderr, "importRDFBytes: no fragment; the import refuses\n");
        return false;
    }
    if (!importConfigGate("importRDFBytes", config) || !importTargetGate("importRDFBytes", *fragment)) {
        return false;
    }
    Report ownReport{memRes};
    return rdfBytesToDNA3Fragment(rdfBytes, *fragment, report != nullptr ? *report : ownReport, config, memRes);
}

}  // namespace dna3tools
