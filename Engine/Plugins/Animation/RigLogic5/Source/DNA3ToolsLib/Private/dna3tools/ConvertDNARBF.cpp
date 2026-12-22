// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "dna3tools/DNAConversion.h"
#include "dna3tools/Loss.h"
#include "dna3tools/MergeGuard.h"

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Views.h>
#include <dna3/types/Aliases.h>

#include <arrayview/ArrayView.h>

#include <n2io/Macros.h>

#include <pma/TypeDefs.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3tools {

dna3::RBFSolverType rbfSolverTypeToDNA3(dna::RBFSolverType v) {
    switch (v) {
    case dna::RBFSolverType::Additive:
        return dna3::RBFSolverType::Additive;
    case dna::RBFSolverType::Interpolative:
        return dna3::RBFSolverType::Interpolative;
    }
    return dna3::RBFSolverType::Invalid;
}

dna::RBFSolverType rbfSolverTypeFromDNA3(dna3::RBFSolverType v) {
    switch (v) {
    case dna3::RBFSolverType::Interpolative:
        return dna::RBFSolverType::Interpolative;
    case dna3::RBFSolverType::Additive:
    case dna3::RBFSolverType::Invalid:
    default:
        return dna::RBFSolverType::Additive;
    }
}

dna3::RBFDistanceMethod rbfDistanceMethodToDNA3(dna::RBFDistanceMethod v) {
    switch (v) {
    case dna::RBFDistanceMethod::Euclidean:
        return dna3::RBFDistanceMethod::Euclidean;
    case dna::RBFDistanceMethod::Quaternion:
        return dna3::RBFDistanceMethod::Quaternion;
    case dna::RBFDistanceMethod::SwingAngle:
        return dna3::RBFDistanceMethod::SwingAngle;
    case dna::RBFDistanceMethod::TwistAngle:
        return dna3::RBFDistanceMethod::TwistAngle;
    }
    return dna3::RBFDistanceMethod::Invalid;
}

dna::RBFDistanceMethod rbfDistanceMethodFromDNA3(dna3::RBFDistanceMethod v) {
    switch (v) {
    case dna3::RBFDistanceMethod::Quaternion:
        return dna::RBFDistanceMethod::Quaternion;
    case dna3::RBFDistanceMethod::SwingAngle:
        return dna::RBFDistanceMethod::SwingAngle;
    case dna3::RBFDistanceMethod::TwistAngle:
        return dna::RBFDistanceMethod::TwistAngle;
    case dna3::RBFDistanceMethod::Euclidean:
    case dna3::RBFDistanceMethod::Invalid:
    default:
        return dna::RBFDistanceMethod::Euclidean;
    }
}

dna3::RBFFunctionType rbfFunctionTypeToDNA3(dna::RBFFunctionType v) {
    switch (v) {
    case dna::RBFFunctionType::Gaussian:
        return dna3::RBFFunctionType::Gaussian;
    case dna::RBFFunctionType::Exponential:
        return dna3::RBFFunctionType::Exponential;
    case dna::RBFFunctionType::Linear:
        return dna3::RBFFunctionType::Linear;
    case dna::RBFFunctionType::Cubic:
        return dna3::RBFFunctionType::Cubic;
    case dna::RBFFunctionType::Quintic:
        return dna3::RBFFunctionType::Quintic;
    }
    return dna3::RBFFunctionType::Invalid;
}

dna::RBFFunctionType rbfFunctionTypeFromDNA3(dna3::RBFFunctionType v) {
    switch (v) {
    case dna3::RBFFunctionType::Exponential:
        return dna::RBFFunctionType::Exponential;
    case dna3::RBFFunctionType::Linear:
        return dna::RBFFunctionType::Linear;
    case dna3::RBFFunctionType::Cubic:
        return dna::RBFFunctionType::Cubic;
    case dna3::RBFFunctionType::Quintic:
        return dna::RBFFunctionType::Quintic;
    case dna3::RBFFunctionType::Gaussian:
    case dna3::RBFFunctionType::Invalid:
    default:
        return dna::RBFFunctionType::Gaussian;
    }
}

dna3::RBFNormalizeMethod rbfNormalizeMethodToDNA3(dna::RBFNormalizeMethod v) {
    switch (v) {
    case dna::RBFNormalizeMethod::OnlyNormalizeAboveOne:
        return dna3::RBFNormalizeMethod::OnlyNormalizeAboveOne;
    case dna::RBFNormalizeMethod::AlwaysNormalize:
        return dna3::RBFNormalizeMethod::AlwaysNormalize;
    }
    return dna3::RBFNormalizeMethod::Invalid;
}

dna::RBFNormalizeMethod rbfNormalizeMethodFromDNA3(dna3::RBFNormalizeMethod v) {
    switch (v) {
    case dna3::RBFNormalizeMethod::AlwaysNormalize:
        return dna::RBFNormalizeMethod::AlwaysNormalize;
    case dna3::RBFNormalizeMethod::OnlyNormalizeAboveOne:
    case dna3::RBFNormalizeMethod::Invalid:
    default:
        return dna::RBFNormalizeMethod::OnlyNormalizeAboveOne;
    }
}

dna3::AutomaticRadiusMode automaticRadiusToDNA3(dna::AutomaticRadius v) {
    switch (v) {
    case dna::AutomaticRadius::On:
        return dna3::AutomaticRadiusMode::On;
    case dna::AutomaticRadius::Off:
        return dna3::AutomaticRadiusMode::Off;
    }
    return dna3::AutomaticRadiusMode::Invalid;
}

dna::AutomaticRadius automaticRadiusFromDNA3(dna3::AutomaticRadiusMode v) {
    switch (v) {
    case dna3::AutomaticRadiusMode::Off:
        return dna::AutomaticRadius::Off;
    case dna3::AutomaticRadiusMode::On:
    case dna3::AutomaticRadiusMode::Invalid:
    default:
        return dna::AutomaticRadius::On;
    }
}

struct DriverRow {
    n2io::PersistentId joint;
    dna3::JointAttribute attribute;
};

// A joint's rotation rows are one family: where any channel of a joint is a
// quaternion component, its Euler rows join the quaternion family at the
// same component.
static void unifyRotationFamilies(pma::Vector<DriverRow>& rows) {
    for (std::size_t r = 0; r < rows.size(); ++r) {
        if (!inFamily(rows[r].attribute, dna3::JointAttribute::QuaternionX, 4u)) {
            continue;
        }
        for (std::size_t k = 0; k < rows.size(); ++k) {
            if (rows[k].joint == rows[r].joint && inFamily(rows[k].attribute, dna3::JointAttribute::EulerX, 3u)) {
                rows[k].attribute = componentAttribute(dna3::JointAttribute::QuaternionX,
                                                       componentOf(rows[k].attribute, dna3::JointAttribute::EulerX, 3u),
                                                       4u);
            }
        }
    }
}

// The row keyed (joint, attribute); rows.length() when none.
static n2io::LengthType driverRowOf(const n2io::Buffer<const n2io::PersistentId>& rowJoints,
                                    const n2io::Buffer<const dna3::JointAttribute>& rowAttributes,
                                    const n2io::PersistentId& joint,
                                    dna3::JointAttribute attribute) {
    const auto numRows = std::min(rowJoints.length(), rowAttributes.length());
    for (n2io::LengthType r = 0; r < numRows; ++r) {
        if (rowJoints[r] == joint && rowAttributes[r] == attribute) {
            return r;
        }
    }
    return numRows;
}

// The driver rows legacy raw controls imply: one per control, in legacy
// control order, rotation families unified per joint; a control driving no
// known joint or naming no channel has no row.
static void collectDriverRows(const av::ConstArrayView<std::uint16_t>& raws,
                              const pma::Vector<ControlDriver>& drivers,
                              pma::Vector<DriverRow>& rows) {
    for (std::size_t k = 0; k < raws.size(); ++k) {
        const std::uint16_t ci = raws[k];
        if (ci >= drivers.size() || drivers[ci].joint == n2io::PersistentId{} ||
            drivers[ci].attribute == dna3::JointAttribute::Invalid) {
            continue;
        }
        rows.push_back(DriverRow{drivers[ci].joint, drivers[ci].attribute});
    }
    unifyRotationFamilies(rows);
}

// Author a solver's driver rows and size its delta matrix [rows x poses],
// zeroed. Each inner resize may relocate the unit, so every column is
// refetched after its own resize. False, reported, when a grow refuses.
static bool authorDriverRows(dna3::Fragment& fragment,
                             std::uint32_t chunk,
                             std::uint32_t slot,
                             const PidVec& rowJoints,
                             const pma::Vector<dna3::JointAttribute>& rowAttributes) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const n2io::LengthType numPoses = static_cast<const dna3::Fragment&>(fragment).rbfSolvers(chunk).rbfPoseIds()[slot].length();
    const auto numRows = static_cast<n2io::LengthType>(rowJoints.size());
    if (!fragment.rbfSolvers(chunk).jointIds()[slot].resize(numRows)) {
        return passRefused("authorDriverRows", "shaping a solver's driver joints");
    }
    if (!fragment.rbfSolvers(chunk).attributes()[slot].resize(numRows)) {
        return passRefused("authorDriverRows", "shaping a solver's driver attributes");
    }
    if (!fragment.rbfSolvers(chunk).deltas()[slot].resize(numRows * numPoses)) {
        return passRefused("authorDriverRows", "shaping a solver's delta matrix");
    }
    {
        auto column = fragment.rbfSolvers(chunk).jointIds()[slot];
        for (std::size_t r = 0; r < numRows; ++r) {
            column[r] = rowJoints[r];
        }
    }
    {
        auto column = fragment.rbfSolvers(chunk).attributes()[slot];
        for (std::size_t r = 0; r < numRows; ++r) {
            column[r] = rowAttributes[r];
        }
    }
    {
        auto deltas = fragment.rbfSolvers(chunk).deltas()[slot];
        for (n2io::LengthType i = 0; i < deltas.length(); ++i) {
            deltas[i] = 0.0f;
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

// Fill a solver's driver rows from DNA's flat values (pose-major, one float
// per raw channel): channel k lands in the row keyed (the joint its control
// drives, the attribute its suffix names), the pose at position p of the
// solver's list reading block p. Rows without a channel keep their value;
// false when a channel of a known joint has no row to land in - the rows do
// not cover what the DNA delivers, so nothing is written.
static bool fillDriverDeltas(n2io::Buffer<float> deltas,
                             const n2io::Buffer<const n2io::PersistentId>& rowJoints,
                             const n2io::Buffer<const dna3::JointAttribute>& rowAttributes,
                             n2io::LengthType numPoses,
                             const av::ConstArrayView<std::uint16_t>& raws,
                             const av::ConstArrayView<float>& vals,
                             const pma::Vector<ControlDriver>& drivers,
                             const pma::PolyAllocator<char>& alloc) {
    const std::size_t numChannels = raws.size();
    if (numChannels == 0u || vals.size() == 0u) {
        return true;
    }
    const n2io::LengthType numRows = std::min(rowJoints.length(), rowAttributes.length());
    auto channelRows = impl::makeVec<DriverRow>(alloc);
    for (std::size_t k = 0; k < numChannels; ++k) {
        const std::uint16_t ci = raws[k];
        const ControlDriver driver = (ci < drivers.size()) ? drivers[ci] : ControlDriver();
        channelRows.push_back(DriverRow{driver.joint, driver.attribute});
    }
    unifyRotationFamilies(channelRows);
    pma::Vector<n2io::LengthType> rowOfChannel(numChannels, numRows, alloc);
    for (std::size_t k = 0; k < numChannels; ++k) {
        if (channelRows[k].joint == n2io::PersistentId{} || channelRows[k].attribute == dna3::JointAttribute::Invalid) {
            continue;
        }
        rowOfChannel[k] = driverRowOf(rowJoints, rowAttributes, channelRows[k].joint, channelRows[k].attribute);
        if (rowOfChannel[k] == numRows) {
            return false;
        }
    }
    if (numPoses == 0u) {
        return true;
    }
    const std::size_t numDNAPoses = vals.size() / numChannels;
    for (std::size_t k = 0; k < numChannels; ++k) {
        const auto r = rowOfChannel[k];
        if (r == numRows) {
            continue;
        }
        for (std::size_t p = 0; p < numPoses && p < numDNAPoses; ++p) {
            N2IO_IGNORE_USELESS_CAST_PUSH
            const n2io::LengthType cell = static_cast<n2io::LengthType>(r * numPoses + p);
            N2IO_IGNORE_USELESS_CAST_POP
            if (cell < deltas.length()) {
                deltas[cell] = vals[p * numChannels + k];
            }
        }
    }
    return true;
}

bool rbfDriverCoverageGate(const dna::RBFBehaviorReader& reader,
                           const dna::DefinitionReader& defReader,
                           Report& report,
                           const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numSolvers = reader.getRBFSolverCount();
    if (numSolvers == 0u) {
        return true;
    }
    // The channels the import will see: the DNA's own names ARE the legacy
    // spellings it records, and a stand-in id per DNA joint keeps the
    // identity - the gate reads no joint of the rig.
    auto jointPidOfName = impl::makeHashed<impl::Map<impl::String, n2io::PersistentId, impl::StringHash>>(alloc);
    for (std::uint16_t g = 0; g < defReader.getJointCount(); ++g) {
        const auto nm = defReader.getJointName(g);
        const auto name = impl::makeString(nm.data(), nm.size(), alloc);
        jointPidOfName[name] = n2io::PersistentId(0u, static_cast<std::uint64_t>(g) + 1u);
    }
    auto names = impl::makeVec<impl::String>(alloc);
    for (std::uint16_t ci = 0; ci < defReader.getRawControlCount(); ++ci) {
        const auto nm = defReader.getRawControlName(ci);
        names.push_back(impl::makeString(nm.data(), nm.size(), alloc));
    }
    const auto channels = controlDriversOf(names, jointPidOfName, alloc);
    auto seen = impl::makeVec<DriverRow>(alloc);
    pma::Vector<impl::DroppedIndices> unresolved(numSolvers, impl::DroppedIndices{}, alloc);
    for (std::uint16_t g = 0; g < numSolvers; ++g) {
        const auto raws = reader.getRBFSolverRawControlIndices(g);
        seen.clear();
        for (std::size_t k = 0; k < raws.size(); ++k) {
            const std::uint16_t ci = raws[k];
            const ControlDriver channel = ci < channels.size() ? channels[ci] : ControlDriver();
            seen.push_back(DriverRow{channel.joint, channel.attribute});
        }
        unifyRotationFamilies(seen);
        for (std::size_t k = 0; k < raws.size(); ++k) {
            const std::uint16_t ci = raws[k];
            const DriverRow& channel = seen[k];
            if (channel.joint == n2io::PersistentId{}) {
                unresolved[g].add(k);
                continue;
            }
            bool repeated = false;
            for (std::size_t s = 0; s < k && !repeated; ++s) {
                repeated = seen[s].joint == channel.joint && seen[s].attribute == channel.attribute;
            }
            const char* refusal = nullptr;
            if (channel.attribute == dna3::JointAttribute::Invalid) {
                refusal = "names no joint channel";
            } else if (repeated) {
                refusal = "repeats an earlier control's joint channel";
            }
            if (refusal != nullptr) {
                std::fprintf(stderr, "importDNABytes: RBF solver %u raw control %u %s; the import refuses\n", g, ci, refusal);
                return false;
            }
        }
        if (unresolved[g].numIndices == raws.size()) {
            std::fprintf(stderr,
                         "importDNABytes: RBF solver %u gives no driver row: none of its raw controls names a "
                         "joint the rig carries (%zu); the import refuses\n",
                         g,
                         unresolved[g].numIndices);
            return false;
        }
    }
    for (std::uint16_t g = 0; g < numSolvers; ++g) {
        impl::reportUnresolvedMembers(report, "rbfSolver", g, "driver channels", unresolved[g], " with their values");
    }
    return true;
}

// The runtime buffer [raw | psd | ml | rbf] DNA's control indices name, each
// control the stored one its DNA enumeration records.
struct DNAControlBuffer {
    PidVec raw;
    PidVec psd;
    PidVec ml;
    PidVec rbf;
    std::uint16_t psdBase;
    std::uint16_t mlBase;
    std::uint16_t rbfBase;

    // The null id for an index no enumeration carries.
    n2io::PersistentId at(std::uint16_t c) const {
        if (c < psdBase) {
            return c < raw.size() ? raw[c] : n2io::PersistentId{};
        }
        if (c < mlBase) {
            const std::uint16_t s = static_cast<std::uint16_t>(c - psdBase);
            return s < psd.size() ? psd[s] : n2io::PersistentId{};
        }
        if (c < rbfBase) {
            const std::uint16_t s = static_cast<std::uint16_t>(c - mlBase);
            return s < ml.size() ? ml[s] : n2io::PersistentId{};
        }
        const std::uint16_t s = static_cast<std::uint16_t>(c - rbfBase);
        return s < rbf.size() ? rbf[s] : n2io::PersistentId{};
    }
};

// The one Loss of the solver at `slot` of `chunk`, holding no deltas and so
// left out of the DNA. Its poses and their controls stay, as poses no solver
// lists, whose controls a legacy reader leaves at 0.
static void reportSolverLeftOutWithoutDeltas(Report& report,
                                             const dna3::Fragment& fragment,
                                             n2io::UnitId chunk,
                                             std::uint32_t slot) {
    const auto solver = fragment.rbfSolvers(chunk);
    const auto poses = entryAt(solver.rbfPoseIds(), slot, n2io::Buffer<const n2io::PersistentId>{});
    const auto nm = entryAt(solver.names(), slot, n2io::Buffer<const char>{});
    char note[320];
    std::snprintf(note,
                  sizeof(note),
                  "rbfSolver \"%.*s\": holds no deltas, a definition a legacy solver cannot state; left out, its %u "
                  "pose(s) kept",
                  impl::printedLength<128>(nm.length()),
                  nm.length() != 0 ? nm.data() : "",
                  static_cast<unsigned>(poses.length()));
    addNote(report, Report::Code::RBFSolverWithoutDeltasLeftOut, note);
}

static DNAControlBuffer dnaControlBufferOf(const dna3::Fragment& fragment,
                                           std::uint16_t numPSDControls,
                                           const pma::PolyAllocator<char>& alloc) {
    DNAControlBuffer buffer{rawControlOrderOf(fragment, Format::DNA, alloc),
                            psdControlOrderOf(fragment, Format::DNA, alloc),
                            mlControlOrderOf(fragment, Format::DNA, alloc),
                            rbfControlOrderOf(fragment, Format::DNA, alloc),
                            std::uint16_t{0},
                            std::uint16_t{0},
                            std::uint16_t{0}};
    buffer.psdBase = static_cast<std::uint16_t>(buffer.raw.size());
    buffer.mlBase = static_cast<std::uint16_t>(buffer.psdBase + numPSDControls);
    buffer.rbfBase = static_cast<std::uint16_t>(buffer.mlBase + buffer.ml.size());
    return buffer;
}

// The inputs of DNA pose `pose` into `facts`, each the control of the
// runtime buffer it indexes; one naming a control the buffer does not carry
// is dropped under `report`.
static void dnaRBFPoseInputFacts(const dna::RBFBehaviorReader& reader,
                                 std::uint16_t pose,
                                 const DNAControlBuffer& controls,
                                 Report& report,
                                 RBFPoseFacts& facts) {
    const auto in = reader.getRBFPoseInputControlIndices(pose);
    impl::DroppedIndices droppedInputs;
    for (std::size_t k = 0; k < in.size(); ++k) {
        const auto control = controls.at(in[k]);
        if (control == n2io::PersistentId{}) {
            droppedInputs.add(k);
        } else {
            facts.inputs.push_back(control);
        }
    }
    impl::reportUnresolvedMembers(report, "rbfPose", pose, "inputs", droppedInputs, "");
}

// What DNA pose `pose` states: its inputs and each output the control of the runtime buffer it indexes, its weight appended
// to `weights`. An output naming a control the buffer does not carry, or
// one that is no RBF control, is dropped with its weight under `report`;
// an emptied output's edge (`deadPoseOutputs`) leaves with its weight.
static void dnaRBFPoseFacts(const dna::RBFBehaviorReader& reader,
                            std::uint16_t pose,
                            const DNAControlBuffer& controls,
                            const pma::Vector<std::uint8_t>& deadPoseOutputs,
                            Report& report,
                            RBFPoseFacts& facts,
                            pma::Vector<float>& weights) {
    dnaRBFPoseInputFacts(reader, pose, controls, report, facts);
    const auto out = reader.getRBFPoseOutputControlIndices(pose);
    const auto w = reader.getRBFPoseOutputControlWeights(pose);
    impl::DroppedIndices droppedOutputs;
    impl::DroppedIndices notRBFOutputs;
    for (std::size_t k = 0; k < out.size(); ++k) {
        if (out[k] >= controls.rbfBase) {
            const std::size_t emptied = static_cast<std::size_t>(out[k] - controls.rbfBase);
            if (emptied < deadPoseOutputs.size() && deadPoseOutputs[emptied] != 0u) {
                continue;
            }
        }
        const auto control = controls.at(out[k]);
        if (control == n2io::PersistentId{}) {
            droppedOutputs.add(k);
            continue;
        }
        if (control.objectType() != dna3::objects::RBFControl) {
            notRBFOutputs.add(k);
            continue;
        }
        facts.outputs.push_back(control);
        weights.push_back(k < w.size() ? w[k] : 0.0f);
    }
    impl::reportUnresolvedMembers(report, "rbfPose", pose, "outputs", droppedOutputs, " with their weights");
    impl::reportUnresolvedMembers(report,
                                  "rbfPose",
                                  pose,
                                  "outputs",
                                  notRBFOutputs,
                                  " with their weights",
                                  Report::Code::RBFPoseOutputsNameNoRBFControl);
}

// What DNA solver `solver` states: its enums, its pose list (`poses`, the
// stored pose of each DNA pose; an index past them the null id) and the
// driver rows its raw controls imply (`drivers`, the driver of each).
static void dnaRBFSolverFacts(const dna::RBFBehaviorReader& reader,
                              std::uint16_t solver,
                              const PidVec& poses,
                              const pma::Vector<ControlDriver>& drivers,
                              RBFSolverFacts& facts,
                              const pma::PolyAllocator<char>& alloc) {
    facts.type = rbfSolverTypeToDNA3(reader.getRBFSolverType(solver));
    facts.distanceMethod = rbfDistanceMethodToDNA3(reader.getRBFSolverDistanceMethod(solver));
    facts.functionType = rbfFunctionTypeToDNA3(reader.getRBFSolverFunctionType(solver));
    const auto listed = reader.getRBFSolverPoseIndices(solver);
    for (std::size_t k = 0; k < listed.size(); ++k) {
        facts.poses.push_back(listed[k] < poses.size() ? poses[listed[k]] : n2io::PersistentId{});
    }
    auto rows = impl::makeVec<DriverRow>(alloc);
    collectDriverRows(reader.getRBFSolverRawControlIndices(solver), drivers, rows);
    for (std::size_t r = 0; r < rows.size(); ++r) {
        facts.rowJoints.push_back(rows[r].joint);
        facts.rowAttributes.push_back(rows[r].attribute);
    }
}

// Where DNA's listings place its RBF solvers and poses. A solver owns the
// coarsest legacy LOD it appears in (the chunk that states no LOD when
// listed nowhere), `solverActive` its listing. A pose follows the schema
// contract (RBFPoseIdTableUnit stores a pose once, at the coarsest
// REFERENCING solver's LOD, active over that prefix); a pose referenced by no
// listed solver parks in the chunk that states no LOD so it still
// round-trips. `held` names each pose a stored solver DNA does not list
// lists, with the owner LOD of that solver's chunk: such a solver, a
// definition a merge keeps as held, places the pose as a listed solver of
// that owner LOD would. A solver of the chunk that states no LOD, held or
// listed nowhere, places no pose.
//
// ACCEPTED dead-reference: a solver's driver rows may name driver joints
// owned at finer LODs (the joint genuinely leaves the skeleton at coarser
// LODs while the solver stays listed). Placement cannot fix that without
// corrupting joint LOD membership; consumers must treat an unresolvable
// driver PID as "solver inactive here".
struct HeldPoseListing {
    std::uint16_t pose;
    std::int32_t ownerLod;
};

struct RBFOwnerLods {
    pma::Vector<std::int32_t> solver;
    pma::Vector<pma::Vector<n2io::UnitId>> solverActive;
    pma::Vector<std::int32_t> pose;
};

static RBFOwnerLods computeRBFOwnerLods(const dna::RBFBehaviorReader& reader,
                                        std::uint16_t numLODs,
                                        const pma::Vector<HeldPoseListing>& held,
                                        const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numPoses = reader.getRBFPoseCount();
    const std::uint16_t numSolvers = reader.getRBFSolverCount();
    const std::uint16_t kUnlistedLod = numLODs;
    RBFOwnerLods owners{pma::Vector<std::int32_t>(numSolvers, -1, alloc),
                        impl::makeVec<pma::Vector<n2io::UnitId>>(alloc),
                        pma::Vector<std::int32_t>(numPoses, -1, alloc)};
    const auto place = [&](std::size_t p, std::int32_t ownerLod) {
        if (ownerLod < static_cast<std::int32_t>(kUnlistedLod) && ownerLod > owners.pose[p]) {
            owners.pose[p] = ownerLod;
        }
    };
    for (const auto& listing : held) {
        place(listing.pose, listing.ownerLod);
    }
    owners.solverActive.resize(numSolvers);
    for (std::uint16_t L = 0; L < numLODs; ++L) {
        const auto idx = reader.getRBFSolverIndicesForLOD(L);
        for (std::size_t i = 0; i < idx.size(); ++i) {
            const std::uint16_t g = idx[i];
            if (g >= numSolvers) {
                continue;
            }
            if (static_cast<std::int32_t>(L) > owners.solver[g]) {
                owners.solver[g] = static_cast<std::int32_t>(L);
            }
            auto& set = owners.solverActive[g];
            if (set.empty() || set.back() != L) {
                set.push_back(L);  // ascending L => sorted
            }
        }
    }
    for (std::uint16_t g = 0; g < numSolvers; ++g) {
        if (owners.solver[g] < 0) {
            owners.solver[g] = static_cast<std::int32_t>(kUnlistedLod);
        }
    }
    for (std::uint16_t g = 0; g < numSolvers; ++g) {
        const auto poses = reader.getRBFSolverPoseIndices(g);
        for (std::size_t k = 0; k < poses.size(); ++k) {
            if (poses[k] < numPoses) {
                place(poses[k], owners.solver[g]);
            }
        }
    }
    for (std::uint16_t p = 0; p < numPoses; ++p) {
        if (owners.pose[p] < 0) {
            owners.pose[p] = static_cast<std::int32_t>(kUnlistedLod);
        }
    }
    return owners;
}

// computeRBFOwnerLods's `held` of a merge: the stored solvers `paired`
// leaves unpaired are those the pairing gate keeps as held.
static pma::Vector<HeldPoseListing> heldSolverPoseListings(const dna3::Fragment& fragment,
                                                           const StoredRBFObjects& paired,
                                                           const pma::PolyAllocator<char>& alloc) {
    auto listings = impl::makeVec<HeldPoseListing>(alloc);
    auto poseIndexOf = impl::makeHashed<impl::PidIndexMap>(alloc);
    for (std::size_t p = 0; p < paired.poses.size(); ++p) {
        const auto index = static_cast<std::uint32_t>(p);
        poseIndexOf.emplace(paired.poses[p], index);
    }
    auto pairedSolvers = impl::makeHashed<impl::PidIndexMap>(alloc);
    const ChunkLODs chunks{fragment, dna3::units::rbfSolverIdTable, alloc};
    const std::uint32_t present{1u};
    for (const auto& solver : paired.solvers) {
        pairedSolvers.emplace(solver, present);
    }
    forEachDefinedObject(fragment, dna3::objects::RBFSolver, [&](n2io::PersistentId id, const dna3algo::ObjectSlot& at) {
        if (pairedSolvers.count(id) != 0u) {
            return true;
        }
        const auto poses = entryAt(fragment.rbfSolvers(at.unit).rbfPoseIds(), at.slot, n2io::Buffer<const n2io::PersistentId>{});
        for (n2io::LengthType k = 0; k < poses.length(); ++k) {
            const auto p = poseIndexOf.find(poses[k]);
            if (p != poseIndexOf.end()) {
                listings.push_back(HeldPoseListing{static_cast<std::uint16_t>(p->second), chunks.ownerOf(at.unit)});
            }
        }
        return true;
    });
    return listings;
}

bool dnaRBFBehaviorToDNA3(const dna::RBFBehaviorReader& reader,
                          std::uint16_t numLODs,
                          std::uint16_t numPSDControls,
                          const pma::Vector<std::uint8_t>& deadPoseOutputs,
                          dna3::Fragment& fragment,
                          StoredRBFObjects& assigned,
                          Report& report,
                          const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numPoses = reader.getRBFPoseCount();
    const std::uint16_t numSolvers = reader.getRBFSolverCount();
    assigned.poses.clear();
    assigned.solvers.clear();
    if (numPoses == 0u && numSolvers == 0u) {
        return true;
    }

    // Read-only lookups go through the const view: the mutable typed accessors
    // auto-create units, stranding empty units at every queried LOD.
    const dna3::Fragment& cfrag = fragment;

    // Legacy drivers are per-channel raw controls: each is one driver row
    // keyed by the joint and attribute its name spells.
    const auto drivers = buildControlDrivers(cfrag, alloc);

    // RBFControl identity is authored by dnaControlIdentitiesToDNA3.

    const auto owners = computeRBFOwnerLods(reader, numLODs, impl::makeVec<HeldPoseListing>(alloc), alloc);
    const auto& solverOwner = owners.solver;
    const auto& solverActive = owners.solverActive;
    const auto& poseOwner = owners.pose;

    // RBFPoses: assign per owner LOD in DNA pose-index order so
    // pid.ordinal() == DNA pose index (the reverse recovers order by sorting
    // on it). Identity resizes run before any variable-size row content.
    if (numPoses > 0u) {
        pma::Vector<std::uint16_t> perLodPoseLen(static_cast<std::size_t>(numLODs) + 1u, 0u, alloc);
        pma::Vector<std::uint16_t> lodOfPose(numPoses, 0u, alloc);
        pma::Vector<std::uint16_t> slotOfPose(numPoses, 0u, alloc);
        for (std::uint16_t p = 0; p < numPoses; ++p) {
            const auto L = static_cast<std::uint16_t>(poseOwner[p]);
            const std::uint16_t slot = perLodPoseLen[L];
            {
                auto ids = fragment.rbfPoses(L).ids();
                if (!ids.resize(slot + 1u)) {
                    return passRefused("dnaRBFBehaviorToDNA3", "assigning an RBF pose's id");
                }
            }
            {
                auto names = fragment.rbfPoses(L).names();
                if (!names.resize(slot + 1u)) {
                    return passRefused("dnaRBFBehaviorToDNA3", "authoring an RBF pose's name");
                }
                const auto nm = reader.getRBFPoseName(p);
                if (!writeStringToBuffer(names[slot], nm.data(), nm.size())) {
                    return passRefused("dnaRBFBehaviorToDNA3", "authoring an RBF pose's name");
                }
            }
            lodOfPose[p] = L;
            slotOfPose[p] = slot;
            perLodPoseLen[L] = static_cast<std::uint16_t>(slot + 1u);
        }
        for (std::uint16_t p = 0; p < numPoses; ++p) {
            assigned.poses.push_back(cfrag.rbfPoses(lodOfPose[p]).ids()[slotOfPose[p]]);
        }

        // Pose outputs store the driven control's PID directly (DNA has no
        // expression graph; DNA3 -> RDF export authors expression nodes from
        // these refs).
        const auto controls = dnaControlBufferOf(cfrag, numPSDControls, alloc);
        RBFPoseFacts facts{impl::makeVec<n2io::PersistentId>(alloc), impl::makeVec<n2io::PersistentId>(alloc)};
        auto weights = impl::makeVec<float>(alloc);
        for (std::uint16_t p = 0; p < numPoses; ++p) {
            const std::uint16_t L = lodOfPose[p];
            const std::uint16_t slot = slotOfPose[p];
            facts.inputs.clear();
            facts.outputs.clear();
            weights.clear();
            dnaRBFPoseFacts(reader, p, controls, deadPoseOutputs, report, facts, weights);
            {
                auto scales = fragment.rbfPoses(L).scales();
                if (!scales.resize(perLodPoseLen[L])) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF pose scales");
                }
                scales[slot] = reader.getRBFPoseScale(p);
            }
            {
                auto ins = fragment.rbfPoses(L).inputControlIds();
                if (!ins.resize(perLodPoseLen[L])) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF pose input lists");
                }
            }
            {
                auto ins = fragment.rbfPoses(L).inputControlIds();
                auto row = ins[slot];
                if (!row.resize(static_cast<n2io::LengthType>(facts.inputs.size()))) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping an RBF pose's input list");
                }
                for (std::uint32_t k = 0; k < facts.inputs.size(); ++k) {
                    row[k] = facts.inputs[k];
                }
            }
            {
                auto outs = fragment.rbfPoses(L).outputRBFControlIds();
                if (!outs.resize(perLodPoseLen[L])) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF pose output lists");
                }
            }
            {
                auto outs = fragment.rbfPoses(L).outputRBFControlIds();
                auto row = outs[slot];
                if (!row.resize(static_cast<n2io::LengthType>(facts.outputs.size()))) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping an RBF pose's output list");
                }
                for (std::uint32_t k = 0; k < facts.outputs.size(); ++k) {
                    row[k] = facts.outputs[k];
                }
            }
            {
                auto ws = fragment.rbfPoses(L).outputControlWeights();
                if (!ws.resize(perLodPoseLen[L])) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF pose output weights");
                }
            }
            {
                auto ws = fragment.rbfPoses(L).outputControlWeights();
                auto row = ws[slot];
                if (!row.resize(static_cast<n2io::LengthType>(weights.size()))) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping an RBF pose's output weights");
                }
                for (std::uint32_t k = 0; k < weights.size(); ++k) {
                    row[k] = weights[k];
                }
            }
        }
    }

    if (numSolvers > 0u) {
        // Assign solver identity in DNA-g order into per-owner-LOD slot maps
        // (ordinal == DNA-g invariant).
        pma::Vector<std::uint16_t> perLodLen(numLODs + 1u, 0u, alloc);
        pma::Vector<std::uint16_t> lodOfSolver(numSolvers, 0u, alloc);
        pma::Vector<std::uint16_t> slotOfSolver(numSolvers, 0u, alloc);
        for (std::uint16_t g = 0; g < numSolvers; ++g) {
            const auto L = static_cast<std::uint16_t>(solverOwner[g]);
            const std::uint16_t slot = perLodLen[L];
            auto ids = fragment.rbfSolvers(L).ids();
            if (!ids.resize(slot + 1u)) {
                return passRefused("dnaRBFBehaviorToDNA3", "assigning an RBF solver's id");
            }
            auto names = fragment.rbfSolvers(L).names();
            if (!names.resize(slot + 1u)) {
                return passRefused("dnaRBFBehaviorToDNA3", "authoring an RBF solver's name");
            }
            const auto nm = reader.getRBFSolverName(g);
            if (!writeStringToBuffer(names[slot], nm.data(), nm.size())) {
                return passRefused("dnaRBFBehaviorToDNA3", "authoring an RBF solver's name");
            }
            lodOfSolver[g] = L;
            slotOfSolver[g] = slot;
            perLodLen[L] = static_cast<std::uint16_t>(slot + 1u);
        }

        // DNA's solver listings where they deviate from the solvers' placement.
        for (std::uint16_t g = 0; g < numSolvers; ++g) {
            const auto pid = cfrag.rbfSolvers(lodOfSolver[g]).ids()[slotOfSolver[g]];
            assigned.solvers.push_back(pid);
            if (!recordListing(fragment,
                               Format::DNA,
                               dna3::units::rbfSolverIdTable,
                               lodOfSolver[g],
                               numLODs,
                               pid,
                               solverActive[g])) {
                return passRefused("dnaRBFBehaviorToDNA3", "recording DNA's LOD listing of an RBF solver as its LOD set");
            }
        }

        // Fill per-solver scalar columns and ragged fields.
        RBFSolverFacts facts{dna3::RBFSolverType::Invalid,
                             dna3::RBFDistanceMethod::Invalid,
                             dna3::RBFFunctionType::Invalid,
                             impl::makeVec<n2io::PersistentId>(alloc),
                             impl::makeVec<n2io::PersistentId>(alloc),
                             impl::makeVec<dna3::JointAttribute>(alloc)};
        for (std::uint16_t g = 0; g < numSolvers; ++g) {
            const std::uint16_t L = lodOfSolver[g];
            const std::uint16_t slot = slotOfSolver[g];
            facts.poses.clear();
            facts.rowJoints.clear();
            facts.rowAttributes.clear();
            dnaRBFSolverFacts(reader, g, assigned.poses, drivers, facts, alloc);

            {
                auto types = fragment.rbfSolvers(L).solverTypes();
                if (!types.resize(perLodLen[L])) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF solver types");
                }
                types[slot] = facts.type;
            }
            {
                auto dm = fragment.rbfSolvers(L).distanceMethods();
                if (!dm.resize(perLodLen[L])) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF solver distance methods");
                }
                dm[slot] = facts.distanceMethod;
            }
            {
                auto ft = fragment.rbfSolvers(L).functionTypes();
                if (!ft.resize(perLodLen[L])) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF solver function types");
                }
                ft[slot] = facts.functionType;
            }
            {
                auto nm = fragment.rbfSolvers(L).normalizeMethods();
                if (!nm.resize(perLodLen[L])) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF solver normalize methods");
                }
                nm[slot] = rbfNormalizeMethodToDNA3(reader.getRBFSolverNormalizeMethod(g));
            }
            {
                auto ar = fragment.rbfSolvers(L).automaticRadiusModes();
                if (!ar.resize(perLodLen[L])) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF solver automatic radii");
                }
                ar[slot] = automaticRadiusToDNA3(reader.getRBFSolverAutomaticRadius(g));
            }
            {
                auto ta = fragment.rbfSolvers(L).axes();
                if (!ta.resize(perLodLen[L])) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF solver twist axes");
                }
                ta[slot] = twistAxisToDNA3(reader.getRBFSolverTwistAxis(g));
            }
            {
                auto rad = fragment.rbfSolvers(L).radii();
                if (!rad.resize(perLodLen[L])) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF solver radii");
                }
                rad[slot] = reader.getRBFSolverRadius(g);
            }
            {
                auto wt = fragment.rbfSolvers(L).weightThresholds();
                if (!wt.resize(perLodLen[L])) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF solver weight thresholds");
                }
                wt[slot] = reader.getRBFSolverWeightThreshold(g);
            }

            const auto raws = reader.getRBFSolverRawControlIndices(g);
            const auto vals = reader.getRBFSolverRawControlValues(g);
            {
                auto pi = fragment.rbfSolvers(L).rbfPoseIds();
                if (!pi.resize(perLodLen[L])) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF solver pose lists");
                }
            }
            {
                auto pi = fragment.rbfSolvers(L).rbfPoseIds();
                auto row = pi[slot];
                if (!row.resize(static_cast<n2io::LengthType>(facts.poses.size()))) {
                    return passRefused("dnaRBFBehaviorToDNA3", "shaping an RBF solver's pose list");
                }
                for (std::size_t k = 0; k < facts.poses.size(); ++k) {
                    row[static_cast<std::uint32_t>(k)] = facts.poses[k];
                }
            }
            if (!fragment.rbfSolvers(L).jointIds().resize(perLodLen[L])) {
                return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF solver driver joints");
            }
            if (!fragment.rbfSolvers(L).attributes().resize(perLodLen[L])) {
                return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF solver driver attributes");
            }
            if (!fragment.rbfSolvers(L).deltas().resize(perLodLen[L])) {
                return passRefused("dnaRBFBehaviorToDNA3", "shaping a LOD's RBF solver delta matrices");
            }
            if (!authorDriverRows(fragment, L, slot, facts.rowJoints, facts.rowAttributes)) {
                return false;
            }
            if (!fillDriverDeltas(fragment.rbfSolvers(L).deltas()[slot],
                                  cfrag.rbfSolvers(L).jointIds()[slot],
                                  cfrag.rbfSolvers(L).attributes()[slot],
                                  static_cast<n2io::LengthType>(facts.poses.size()),
                                  raws,
                                  vals,
                                  drivers,
                                  alloc)) {
                assert(false && "a channel the solver's own rows do not carry");
                return false;
            }
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool dnaRBFEnrichToDNA3(const dna::RBFBehaviorReader& reader,
                        std::uint16_t numLODs,
                        std::uint16_t numPSDControls,
                        const pma::Vector<std::uint8_t>& deadPoseOutputs,
                        const StoredRBFObjects& paired,
                        dna3::Fragment& fragment,
                        Report& report,
                        const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint16_t numPoses = reader.getRBFPoseCount();
    const std::uint16_t numSolvers = reader.getRBFSolverCount();
    if (numPoses == 0u && numSolvers == 0u) {
        return true;
    }
    const dna3::Fragment& cfrag = fragment;
    const auto unpaired = []() {
        assert(false && "dnaRBFEnrichToDNA3 was handed another pairing than rbfPairingGate's");
        return false;
    };
    if (paired.poses.size() != numPoses || paired.solvers.size() != numSolvers) {
        return unpaired();
    }
    const auto drivers = buildControlDrivers(cfrag, alloc);
    const auto controls = dnaControlBufferOf(cfrag, numPSDControls, alloc);
    // Each pose's output weights, kept from the judgement for the rows below.
    auto weightsOf = impl::makeVec<pma::Vector<float>>(alloc);
    weightsOf.resize(numPoses);
    const auto unnumbered = unnumberedObjects(cfrag, Format::DNA, kBufferControlTypes, alloc);
    if (!rbfPairsAgree(
            "importDNABytes",
            "DNA",
            cfrag,
            paired,
            [&](std::uint16_t solver) { return reader.getRBFSolverName(solver); },
            [&](std::uint16_t solver, RBFSolverFacts& facts) {
                dnaRBFSolverFacts(reader, solver, paired.poses, drivers, facts, alloc);
            },
            [&](std::uint16_t pose) { return reader.getRBFPoseName(pose); },
            [&](std::uint16_t pose, RBFPoseFacts& facts) {
                dnaRBFPoseFacts(reader, pose, controls, deadPoseOutputs, report, facts, weightsOf[pose]);
            },
            unnumbered,
            alloc)) {
        return false;
    }

    {
        const auto owners = computeRBFOwnerLods(reader, numLODs, heldSolverPoseListings(cfrag, paired, alloc), alloc);
        for (std::uint16_t g = 0; g < numSolvers; ++g) {
            const auto owner = static_cast<std::uint16_t>(owners.solver[g]);
            const bool placed = placeAtOwnerLod(
                paired.solvers[g],
                owner,
                chunkSpanOf(cfrag),
                [&](std::uint16_t L) { return fragment.rbfSolvers(L); },
                [&](std::uint32_t L) { return cfrag.rbfSolvers(L); });
            if (!placed) {
                return passRefused("dnaRBFEnrichToDNA3", "moving an RBF solver to the LOD DNA lists it down to");
            }
            if (!recordListing(fragment,
                               Format::DNA,
                               dna3::units::rbfSolverIdTable,
                               owner,
                               numLODs,
                               paired.solvers[g],
                               owners.solverActive[g])) {
                return passRefused("dnaRBFEnrichToDNA3", "recording DNA's LOD listing of an RBF solver as its LOD set");
            }
        }
        for (std::uint16_t p = 0; p < numPoses; ++p) {
            const bool placed = placeAtOwnerLod(
                paired.poses[p],
                static_cast<std::uint16_t>(owners.pose[p]),
                chunkSpanOf(cfrag),
                [&](std::uint16_t L) { return fragment.rbfPoses(L); },
                [&](std::uint32_t L) { return cfrag.rbfPoses(L); });
            if (!placed) {
                return passRefused("dnaRBFEnrichToDNA3", "moving an RBF pose to the LOD of the solvers listing it");
            }
        }
    }

    if (numPoses > 0u) {
        const auto slots = objectSlots(cfrag, dna3::objects::RBFPose, alloc);
        for (std::uint16_t pIdx = 0; pIdx < numPoses; ++pIdx) {
            const auto stored = slots.find(paired.poses[pIdx]);
            if (stored == slots.end()) {
                return unpaired();
            }
            const auto L = stored->second.unit;
            const auto slot = static_cast<std::uint32_t>(stored->second.slot);
            // The unit each paired pose is held at, wherever that is, is shaped to its ids.
            const auto n = cfrag.rbfPoses(L).ids().length();
            if (!fragment.rbfPoses(L).scales().resize(n)) {
                return passRefused("dnaRBFEnrichToDNA3", "shaping a LOD's RBF pose scales");
            }
            if (!fragment.rbfPoses(L).outputControlWeights().resize(n)) {
                return passRefused("dnaRBFEnrichToDNA3", "shaping a LOD's RBF pose output weights");
            }
            {
                auto scales = fragment.rbfPoses(L).scales();
                scales[slot] = reader.getRBFPoseScale(pIdx);
            }
            // DNA's weights in the places of the outputs DNA states; an
            // output naming a control of `unnumbered` keeps its own.
            auto weights = impl::makeVec<float>(alloc);
            {
                const auto outputs =
                    entryAt(cfrag.rbfPoses(L).outputRBFControlIds(), slot, n2io::Buffer<const n2io::PersistentId>{});
                const auto storedWeights = entryAt(cfrag.rbfPoses(L).outputControlWeights(), slot, n2io::Buffer<const float>{});
                const auto& stated = weightsOf[pIdx];
                std::size_t next = 0u;
                for (n2io::LengthType k = 0; k < outputs.length(); ++k) {
                    if (unnumbered.count(outputs[k]) != 0u) {
                        weights.push_back(k < storedWeights.length() ? storedWeights[k] : 0.0f);
                    } else if (next < stated.size()) {
                        weights.push_back(stated[next++]);
                    }
                }
                weights.insert(weights.end(), stated.begin() + static_cast<std::ptrdiff_t>(next), stated.end());
            }
            {
                auto wrow = fragment.rbfPoses(L).outputControlWeights()[slot];
                if (!wrow.resize(static_cast<n2io::LengthType>(weights.size()))) {
                    return passRefused("dnaRBFEnrichToDNA3", "shaping an RBF pose's output weights");
                }
            }
            {
                auto wrow = fragment.rbfPoses(L).outputControlWeights()[slot];
                for (std::uint32_t k = 0; k < weights.size() && k < wrow.length(); ++k) {
                    wrow[k] = weights[k];
                }
            }
        }
    }

    if (numSolvers > 0u) {
        const auto slots = objectSlots(cfrag, dna3::objects::RBFSolver, alloc);
        for (std::uint16_t g = 0; g < numSolvers; ++g) {
            const auto stored = slots.find(paired.solvers[g]);
            if (stored == slots.end()) {
                return unpaired();
            }
            const auto L = stored->second.unit;
            const auto slot = static_cast<std::uint32_t>(stored->second.slot);
            // The unit each paired solver is held at, wherever that is, is shaped to its ids.
            const auto n = cfrag.rbfSolvers(L).ids().length();
            if (!fragment.rbfSolvers(L).normalizeMethods().resize(n)) {
                return passRefused("dnaRBFEnrichToDNA3", "shaping a LOD's RBF solver normalize methods");
            }
            if (!fragment.rbfSolvers(L).automaticRadiusModes().resize(n)) {
                return passRefused("dnaRBFEnrichToDNA3", "shaping a LOD's RBF solver automatic radii");
            }
            if (!fragment.rbfSolvers(L).axes().resize(n)) {
                return passRefused("dnaRBFEnrichToDNA3", "shaping a LOD's RBF solver twist axes");
            }
            if (!fragment.rbfSolvers(L).radii().resize(n)) {
                return passRefused("dnaRBFEnrichToDNA3", "shaping a LOD's RBF solver radii");
            }
            if (!fragment.rbfSolvers(L).weightThresholds().resize(n)) {
                return passRefused("dnaRBFEnrichToDNA3", "shaping a LOD's RBF solver weight thresholds");
            }
            if (!fragment.rbfSolvers(L).deltas().resize(n)) {
                return passRefused("dnaRBFEnrichToDNA3", "shaping a LOD's RBF solver delta matrices");
            }
            {
                auto col = fragment.rbfSolvers(L).normalizeMethods();
                col[slot] = rbfNormalizeMethodToDNA3(reader.getRBFSolverNormalizeMethod(g));
            }
            {
                auto col = fragment.rbfSolvers(L).automaticRadiusModes();
                col[slot] = automaticRadiusToDNA3(reader.getRBFSolverAutomaticRadius(g));
            }
            {
                auto col = fragment.rbfSolvers(L).axes();
                col[slot] = twistAxisToDNA3(reader.getRBFSolverTwistAxis(g));
            }
            {
                auto col = fragment.rbfSolvers(L).radii();
                col[slot] = reader.getRBFSolverRadius(g);
            }
            {
                auto col = fragment.rbfSolvers(L).weightThresholds();
                col[slot] = reader.getRBFSolverWeightThreshold(g);
            }
            // The stored rows and pose list are the DNA's: the delta matrix
            // is [rows x poses], cells it gains zero.
            const auto noIds = n2io::Buffer<const n2io::PersistentId>{};
            const n2io::LengthType listed = entryAt(cfrag.rbfSolvers(L).rbfPoseIds(), slot, noIds).length();
            {
                const n2io::LengthType cells = entryAt(cfrag.rbfSolvers(L).jointIds(), slot, noIds).length() * listed;
                const n2io::LengthType had = cfrag.rbfSolvers(L).deltas()[slot].length();
                if (!fragment.rbfSolvers(L).deltas()[slot].resize(cells)) {
                    return passRefused("dnaRBFEnrichToDNA3", "shaping a solver's delta matrix");
                }
                auto deltas = fragment.rbfSolvers(L).deltas()[slot];
                for (n2io::LengthType i = had; i < deltas.length(); ++i) {
                    deltas[i] = 0.0f;
                }
            }
            // Read after the resize, which may relocate the unit.
            const auto rowJoints = entryAt(cfrag.rbfSolvers(L).jointIds(), slot, noIds);
            const auto rowAttributes =
                entryAt(cfrag.rbfSolvers(L).attributes(), slot, n2io::Buffer<const dna3::JointAttribute>{});
            if (!fillDriverDeltas(fragment.rbfSolvers(L).deltas()[slot],
                                  rowJoints,
                                  rowAttributes,
                                  listed,
                                  reader.getRBFSolverRawControlIndices(g),
                                  reader.getRBFSolverRawControlValues(g),
                                  drivers,
                                  alloc)) {
                assert(false && "rbfPairsAgree admitted a solver whose rows are not the DNA's");
                return false;
            }
        }
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

bool dna3RBFBehaviorToDNA(const dna3::Fragment& fragment,
                          dna::RBFBehaviorWriter& writer,
                          std::uint16_t numLODs,
                          std::uint16_t finestLOD,
                          DNALayersWritten& written,
                          Report& report,
                          const pma::PolyAllocator<char>& alloc) {
    // Solver inputs are joints: their DNA channel control indices come back
    // by legacy name, in the legacy numbering.
    const auto jointNames = legacyJointNames(fragment, alloc);
    const auto controlNameToIdx = legacyRawControlIndexOf(legacyRawControls(fragment, alloc), alloc);
    // Pose inputs and outputs are control PIDs; resolve straight to a
    // runtime buffer index [raw | psd | ml | rbf].
    const auto bufferIndex = buildControlBufferIndex(fragment, alloc);
    const auto& ctlPidToBufferIdx = bufferIndex.pidToIdx;
    // The outputs a reader without the RBF Ext layer synthesises for pose g:
    // its own control, [raw | psd | ml] past it, at weight 1, and no inputs.
    const std::uint32_t synthesisedOutputBase =
        static_cast<std::uint32_t>(bufferIndex.numRaws) + bufferIndex.numPSDs + bufferIndex.numMLs;

    // Poses: stored once at the chunk of their owner LOD (coarsest
    // referencing solver's LOD; the chunk of no LOD for unreferenced).
    // Gathered across the chunks the export writes, sorted by ordinal (== DNA pose index) to
    // recover DNA's flat authoring order.
    struct PoseRef {
        n2io::PersistentId pid;
        n2io::UnitId chunk;
        std::uint32_t slot;
    };
    auto poseRefs = impl::makeVec<PoseRef>(alloc);
    const ChunkLODs poseChunks{fragment, dna3::units::rbfPoseIdTable, alloc};
    poseChunks.visitChunks([&](n2io::UnitId chunk) {
        if (!poseChunks.isOwnerChunk(chunk)) {
            return true;
        }
        const auto ids = fragment.rbfPoses(chunk).ids();
        for (std::uint32_t i = 0; i < ids.length(); ++i) {
            poseRefs.push_back({ids[i], chunk, i});
        }
        return true;
    });
    std::sort(poseRefs.begin(), poseRefs.end(), [](const PoseRef& a, const PoseRef& b) {
        return a.pid.ordinal() < b.pid.ordinal();
    });
    // DNA pose index = recorded DNA enumeration order (ordinal fallback).
    {
        const auto poseFmtIdx = pidToFormatIdx(rbfPoseOrderOf(fragment, Format::DNA, alloc), alloc);
        std::stable_sort(poseRefs.begin(), poseRefs.end(), [&](const PoseRef& a, const PoseRef& b) {
            const auto ia = poseFmtIdx.find(a.pid);
            const auto ib = poseFmtIdx.find(b.pid);
            const std::uint32_t ra = (ia != poseFmtIdx.end()) ? ia->second : 0xFFFFu;
            const std::uint32_t rb = (ib != poseFmtIdx.end()) ? ib->second : 0xFFFFu;
            return ra < rb;
        });
    }
    for (std::size_t g = poseRefs.size(); g-- > 0;) {
        const auto& ref = poseRefs[g];
        const auto view = fragment.rbfPoses(ref.chunk);
        const auto names = view.names();
        const auto scales = view.scales();
        const auto ins = view.inputControlIds();
        const auto outs = view.outputRBFControlIds();
        const auto ws = view.outputControlWeights();
        const std::uint16_t gi = static_cast<std::uint16_t>(g);
        const auto nm = entryAt(names, ref.slot, n2io::Buffer<const char>{});
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto s = impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        writer.setRBFPoseName(gi, s.c_str());
        writer.setRBFPoseScale(gi, entryAt(scales, ref.slot, 0.0f));
        written.rbfBehavior = true;
        {
            const auto row = entryAt(ins, ref.slot, n2io::Buffer<const n2io::PersistentId>{});
            auto arr = impl::makeVec<std::uint16_t>(alloc);
            impl::DroppedIndices unnumbered;
            for (std::uint32_t k = 0; k < row.length(); ++k) {
                const auto it = ctlPidToBufferIdx.find(row[k]);
                if (it == ctlPidToBufferIdx.end()) {
                    unnumbered.add(k);
                    continue;
                }
                arr.push_back(it->second);
            }
            impl::reportUnresolvedMembers(report,
                                          "rbfPose",
                                          g,
                                          "input controls",
                                          unnumbered,
                                          "",
                                          Report::Code::ReferencesNameNoExportedObject);
            writer.setRBFPoseInputControlIndices(gi, arr.data(), static_cast<std::uint16_t>(arr.size()));
            if (!arr.empty()) {
                written.rbfBehaviorExt = true;
            }
        }
        {
            // An output and its weight are parallel: one the buffer does not
            // number leaves with its weight.
            const auto row = entryAt(outs, ref.slot, n2io::Buffer<const n2io::PersistentId>{});
            const auto weights = entryAt(ws, ref.slot, n2io::Buffer<const float>{});
            auto arr = impl::makeVec<std::uint16_t>(alloc);
            auto kept = impl::makeVec<float>(alloc);
            impl::DroppedIndices unnumbered;
            for (std::uint32_t k = 0; k < row.length(); ++k) {
                const auto ri = ctlPidToBufferIdx.find(row[k]);
                if (ri == ctlPidToBufferIdx.end()) {
                    unnumbered.add(k);
                    continue;
                }
                arr.push_back(ri->second);
                if (k < weights.length()) {
                    kept.push_back(weights[k]);
                }
            }
            for (std::uint32_t k = static_cast<std::uint32_t>(row.length()); k < weights.length(); ++k) {
                kept.push_back(weights[k]);
            }
            impl::reportUnresolvedMembers(report,
                                          "rbfPose",
                                          g,
                                          "output controls",
                                          unnumbered,
                                          " with their weights",
                                          Report::Code::ReferencesNameNoExportedObject);
            writer.setRBFPoseOutputControlIndices(gi, arr.data(), static_cast<std::uint16_t>(arr.size()));
            if (arr.size() != 1u || arr[0] != synthesisedOutputBase + g) {
                written.rbfBehaviorExt = true;
            }
            writer.setRBFPoseOutputControlWeights(gi, kept.data(), static_cast<std::uint16_t>(kept.size()));
            if (kept.size() != 1u || kept[0] != 1.0f) {
                written.rbfBehaviorExt = true;
            }
        }
    }

    // Pose controls: gather names across LODs by ordinal (== DNA index).
    {
        const auto names = namesInOrder([&](std::uint32_t chunk) { return fragment.rbfControls(chunk); },
                                        ChunkLODs{fragment, dna3::units::rbfControlIdTable, alloc},
                                        rbfControlOrderOf(fragment, Format::DNA, alloc),
                                        alloc);
        if (names.size() != poseRefs.size()) {
            written.rbfBehaviorExt = true;
        }
        for (std::size_t i = names.size(); i-- > 0;) {
            writer.setRBFPoseControlName(static_cast<std::uint16_t>(i), names[i].c_str());
            if (i < poseRefs.size()) {
                const auto poseName =
                    entryAt(fragment.rbfPoses(poseRefs[i].chunk).names(), poseRefs[i].slot, n2io::Buffer<const char>{});
                N2IO_IGNORE_USELESS_CAST_PUSH
                const bool asPose = names[i].size() == static_cast<std::size_t>(poseName.length()) &&
                                    std::memcmp(names[i].data(), poseName.data(), names[i].size()) == 0;
                N2IO_IGNORE_USELESS_CAST_POP
                if (!asPose) {
                    written.rbfBehaviorExt = true;
                }
            }
        }
    }

    // Solvers: walk the chunks the export writes, sort by pid.ordinal
    // (== DNA-g), then emit hyperparameters + ragged fields per solver.
    struct SolverEntry {
        n2io::PersistentId pid;
        n2io::UnitId chunk;
        std::uint32_t slot;
    };
    auto entries = impl::makeVec<SolverEntry>(alloc);
    const ChunkLODs solverChunks{fragment, dna3::units::rbfSolverIdTable, alloc};
    solverChunks.visitChunks([&](n2io::UnitId chunk) {
        if (!solverChunks.isOwnerChunk(chunk)) {
            return true;
        }
        const auto ids = fragment.rbfSolvers(chunk).ids();
        for (std::uint32_t i = 0; i < ids.length(); ++i) {
            entries.push_back({ids[i], chunk, i});
        }
        return true;
    });
    std::sort(entries.begin(), entries.end(), [](const SolverEntry& a, const SolverEntry& b) {
        return a.pid.ordinal() < b.pid.ordinal();
    });
    // DNA solver index = recorded DNA enumeration order (ordinal fallback).
    {
        const auto solverFmtIdx = pidToFormatIdx(rbfSolverOrderOf(fragment, Format::DNA, alloc), alloc);
        std::stable_sort(entries.begin(), entries.end(), [&](const SolverEntry& a, const SolverEntry& b) {
            const auto ia = solverFmtIdx.find(a.pid);
            const auto ib = solverFmtIdx.find(b.pid);
            const std::uint32_t ra = (ia != solverFmtIdx.end()) ? ia->second : 0xFFFFu;
            const std::uint32_t rb = (ib != solverFmtIdx.end()) ? ib->second : 0xFFFFu;
            return ra < rb;
        });
    }
    {
        std::size_t numKept = 0;
        for (std::size_t g = 0; g < entries.size(); ++g) {
            if (rbfSolverHoldsNoDeltas(fragment, entries[g].chunk, entries[g].slot)) {
                reportSolverLeftOutWithoutDeltas(report, fragment, entries[g].chunk, entries[g].slot);
            } else {
                entries[numKept++] = entries[g];
            }
        }
        entries.resize(numKept);
    }

    // Pose PID -> DNA pose index (== ordinal-sorted position in poseRefs).
    auto posePidToIdx = impl::makeHashed<impl::PidIndexMap>(alloc);
    posePidToIdx.reserve(poseRefs.size());
    for (std::size_t i = 0; i < poseRefs.size(); ++i) {
        const std::uint32_t index = static_cast<std::uint32_t>(i);
        posePidToIdx.emplace(poseRefs[i].pid, index);
    }

    // Emit per-solver data in DNA-g order.
    impl::sizeLegacyTable<std::uint16_t>(entries.size(), [&](std::uint16_t last) { writer.setRBFSolverName(last, ""); });
    for (std::size_t g = 0; g < entries.size(); ++g) {
        const auto& e = entries[g];
        const auto solver = fragment.rbfSolvers(e.chunk);
        const auto names = solver.names();
        const auto types = solver.solverTypes();
        const auto dms = solver.distanceMethods();
        const auto fts = solver.functionTypes();
        const auto nms = solver.normalizeMethods();
        const auto ars = solver.automaticRadiusModes();
        const auto tas = solver.axes();
        const auto rads = solver.radii();
        const auto wts = solver.weightThresholds();
        const auto rbfPoseIds = solver.rbfPoseIds();
        const auto rowJointsCol = solver.jointIds();
        const auto rowAttributesCol = solver.attributes();
        const auto deltasCol = solver.deltas();

        const auto nm = entryAt(names, e.slot, n2io::Buffer<const char>{});
        N2IO_IGNORE_USELESS_CAST_PUSH
        const auto s = impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        const std::uint16_t gi = static_cast<std::uint16_t>(g);
        writer.setRBFSolverName(gi, s.c_str());
        written.rbfBehavior = true;
        writer.setRBFSolverType(gi, rbfSolverTypeFromDNA3(entryAt(types, e.slot, dna3::RBFSolverType{})));
        writer.setRBFSolverDistanceMethod(gi, rbfDistanceMethodFromDNA3(entryAt(dms, e.slot, dna3::RBFDistanceMethod{})));
        writer.setRBFSolverFunctionType(gi, rbfFunctionTypeFromDNA3(entryAt(fts, e.slot, dna3::RBFFunctionType{})));
        writer.setRBFSolverNormalizeMethod(gi, rbfNormalizeMethodFromDNA3(entryAt(nms, e.slot, dna3::RBFNormalizeMethod{})));
        writer.setRBFSolverAutomaticRadius(gi, automaticRadiusFromDNA3(entryAt(ars, e.slot, dna3::AutomaticRadiusMode{})));
        writer.setRBFSolverTwistAxis(gi, twistAxisFromDNA3(entryAt(tas, e.slot, dna3::TwistAxis::Invalid)));
        writer.setRBFSolverRadius(gi, entryAt(rads, e.slot, 0.0f));
        writer.setRBFSolverWeightThreshold(gi, entryAt(wts, e.slot, 0.0f));
        {
            const auto row = entryAt(rbfPoseIds, e.slot, n2io::Buffer<const n2io::PersistentId>{});
            N2IO_IGNORE_USELESS_CAST_PUSH
            pma::Vector<std::uint16_t> arr(static_cast<std::size_t>(row.length()), std::uint16_t{}, alloc);
            N2IO_IGNORE_USELESS_CAST_POP
            // The solver's raw control values hold a column per pose of its
            // list: a pose DNA's list does not number has no index and no
            // drop leaves its column behind.
            for (std::uint32_t k = 0; k < row.length(); ++k) {
                auto it = posePidToIdx.find(row[k]);
                if (it == posePidToIdx.end()) {
                    std::fprintf(stderr,
                                 "exportDNAStream: RBF solver %u \"%s\" lists at %u an RBF pose (ordinal %u) DNA's pose list "
                                 "does not number; DNA requires every pose of a solver in that list; the export refuses\n",
                                 static_cast<unsigned>(gi),
                                 s.c_str(),
                                 k,
                                 row[k].ordinal());
                    return false;
                }
                arr[k] = static_cast<std::uint16_t>(it->second);
            }
            writer.setRBFSolverPoseIndices(gi, arr.data(), static_cast<std::uint16_t>(arr.size()));
        }
        {
            // Legacy drivers are dense per input: the distinct joints of the
            // rows in first-row order, and per joint every channel of each
            // family it has a row in - translation `.tx/.ty/.tz`, rotation in
            // the rows' own family (four channels for quaternion rows, three
            // for Euler ones), scale `.sx/.sy/.sz` - read from the row or 0
            // without one. A missing control, a row no legacy channel can
            // carry, or a joint mixing both rotation families refuses.
            const auto rowJoints = entryAt(rowJointsCol, e.slot, n2io::Buffer<const n2io::PersistentId>{});
            const auto rowAttributes = entryAt(rowAttributesCol, e.slot, n2io::Buffer<const dna3::JointAttribute>{});
            const auto deltas = entryAt(deltasCol, e.slot, n2io::Buffer<const float>{});
            const n2io::LengthType poseTotal = entryAt(rbfPoseIds, e.slot, n2io::Buffer<const n2io::PersistentId>{}).length();
            const n2io::LengthType numRows = std::min(rowJoints.length(), rowAttributes.length());
            auto joints = impl::makeVec<n2io::PersistentId>(alloc);
            for (n2io::LengthType r = 0; r < numRows; ++r) {
                if (std::find(joints.begin(), joints.end(), rowJoints[r]) == joints.end()) {
                    joints.push_back(rowJoints[r]);
                }
            }
            auto indices = impl::makeVec<std::uint16_t>(alloc);
            auto rows = impl::makeVec<n2io::LengthType>(alloc);
            for (std::size_t j = 0; j < joints.size(); ++j) {
                const auto nameAt = jointNames.find(joints[j]);
                if (nameAt == jointNames.end() || nameAt->second.empty()) {
                    std::fprintf(stderr,
                                 "exportDNAStream: RBF solver %u input %u names no joint; legacy DNA cannot "
                                 "express it\n",
                                 gi,
                                 static_cast<unsigned>(j));
                    return false;
                }
                const impl::String& jn = nameAt->second;
                bool quaternion = false;
                bool euler = false;
                for (n2io::LengthType r = 0; r < numRows; ++r) {
                    if (!(rowJoints[r] == joints[j])) {
                        continue;
                    }
                    quaternion = quaternion || inFamily(rowAttributes[r], dna3::JointAttribute::QuaternionX, 4u);
                    euler = euler || inFamily(rowAttributes[r], dna3::JointAttribute::EulerX, 3u);
                }
                if (quaternion && euler) {
                    std::fprintf(stderr,
                                 "exportDNAStream: RBF solver %u joint \"%s\" mixes Euler and quaternion "
                                 "rotation rows; legacy DNA cannot express it\n",
                                 gi,
                                 jn.c_str());
                    return false;
                }
                // Rotation spelling: `.q*` for quaternion rows where the rig carries
                // the joint's `.qx`, `.rx/.ry/.rz` for Euler rows where it carries
                // one of them, the bare `.x/.y/.z/.w` otherwise.
                bool eulerNamed = false;
                for (const auto& suffix : rotationChannelSuffixesEulerNamed()) {
                    eulerNamed = eulerNamed || controlNameToIdx.find(jn + suffix) != controlNameToIdx.end();
                }
                const bool quatNamed = controlNameToIdx.find(jn + rotationChannelSuffixesQuat()[0]) != controlNameToIdx.end();
                for (n2io::LengthType r = 0; r < numRows; ++r) {
                    if (!(rowJoints[r] == joints[j])) {
                        continue;
                    }
                    const auto attribute = static_cast<std::uint8_t>(rowAttributes[r]);
                    const bool known = attribute >= static_cast<std::uint8_t>(dna3::JointAttribute::TranslationX) &&
                                       attribute <= static_cast<std::uint8_t>(dna3::JointAttribute::ScaleZ);
                    if (!known) {
                        std::fprintf(stderr,
                                     "exportDNAStream: RBF solver %u row %u on joint \"%s\" has no legacy "
                                     "channel; legacy DNA cannot express it\n",
                                     gi,
                                     static_cast<unsigned>(r),
                                     jn.c_str());
                        return false;
                    }
                }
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
                struct Family {
                    const dna3::JointAttribute* attributes;
                    std::uint32_t channels;
                    const char* const* suffixes;
                };
                const auto quatSuffixes = rotationChannelSuffixesQuat();
                const auto bareSuffixes = rotationChannelSuffixesEuler();
                const auto eulerNamedSuffixes = rotationChannelSuffixesEulerNamed();
                const auto translation = translationChannelSuffixes();
                const auto scale = scaleChannelSuffixes();
                const Family families[] = {
                    {kTranslation, 3u, translation.data()},
                    {quaternion ? kQuaternion : kEuler,
                     quaternion ? 4u : 3u,
                     quaternion ? (quatNamed ? quatSuffixes.data() : bareSuffixes.data())
                                : (eulerNamed ? eulerNamedSuffixes.data() : bareSuffixes.data())},
                    {kScale, 3u, scale.data()},
                };
                for (const auto& family : families) {
                    bool present = false;
                    for (n2io::LengthType r = 0; r < numRows && !present; ++r) {
                        if (!(rowJoints[r] == joints[j])) {
                            continue;
                        }
                        for (std::uint32_t c = 0; c < family.channels && !present; ++c) {
                            present = rowAttributes[r] == family.attributes[c];
                        }
                    }
                    if (!present) {
                        continue;
                    }
                    for (std::uint32_t c = 0; c < family.channels; ++c) {
                        const auto it = controlNameToIdx.find(jn + family.suffixes[c]);
                        if (it == controlNameToIdx.end()) {
                            std::fprintf(stderr,
                                         "exportDNAStream: RBF solver %u input joint \"%s\" has no raw control "
                                         "%s%s; legacy DNA cannot express it\n",
                                         gi,
                                         jn.c_str(),
                                         jn.c_str(),
                                         family.suffixes[c]);
                            return false;
                        }
                        indices.push_back(it->second);
                        rows.push_back(driverRowOf(rowJoints, rowAttributes, joints[j], family.attributes[c]));
                    }
                }
            }
            writer.setRBFSolverRawControlIndices(gi, indices.data(), static_cast<std::uint16_t>(indices.size()));
            auto arr = impl::makeVec<float>(alloc);
            arr.reserve(rows.size() * static_cast<std::size_t>(poseTotal));
            for (n2io::LengthType p = 0; p < poseTotal; ++p) {
                for (std::size_t k = 0; k < rows.size(); ++k) {
                    const n2io::LengthType cell = rows[k] * poseTotal + p;
                    arr.push_back(rows[k] != numRows && cell < deltas.length() ? deltas[cell] : 0.0f);
                }
            }
            writer.setRBFSolverRawControlValues(gi, arr.data(), static_cast<std::uint16_t>(arr.size()));
        }
    }

    // Per-LOD solver activation from the placements, under DNA's own
    // listing where the import recorded one; lists hold the entries' ranks,
    // ascending. Emit with dedup.
    {
        auto rankOf = impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, std::uint16_t>>(alloc);
        rankOf.reserve(entries.size());
        auto rankOrder = impl::makeVec<n2io::PersistentId>(alloc);
        rankOrder.reserve(entries.size());
        for (std::size_t g = 0; g < entries.size(); ++g) {
            const std::uint16_t rank = static_cast<std::uint16_t>(g);
            rankOf.emplace(entries[g].pid, rank);
            rankOrder.push_back(entries[g].pid);
        }
        auto perLod = activeRanksPerLod(fragment, dna3::objects::RBFSolver, numLODs, rankOf, "rbfSolvers", report, alloc);
        applyFormatLODSets(perLod, rankOrder, readFormatLODSets(fragment, Format::DNA, alloc));
        emitLODIndicesWithDedup(
            perLod,
            finestLOD,
            [&](std::uint16_t idx, const std::uint16_t* data, std::uint16_t numIndices) {
                writer.setRBFSolverIndices(idx, data, numIndices);
            },
            [&](std::uint16_t lod, std::uint16_t idx) { writer.setLODRBFSolverMapping(lod, idx); });
    }
    return true;
}

}  // namespace dna3tools
