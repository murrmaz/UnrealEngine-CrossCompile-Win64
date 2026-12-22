// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "dna3tools/DNAConversion.h"
#include "dna3tools/GUIToRaw.h"
#include "dna3tools/Loss.h"
#include "dna3tools/MergeGuard.h"
#include "dna3tools/PSDInputs.h"
#include "dna3tools/ReportAccess.h"

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Views.h>
#include <dna3/types/Aliases.h>
#include <dna3algo/Objects.h>

#include <arrayview/ArrayView.h>

#include <n2io/Macros.h>

#include <pma/TypeDefs.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <utility>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3tools {

bool
numMLPOutputsOf(const dna::Reader& reader, std::uint16_t mlType, std::uint16_t opSet, std::uint16_t op, std::size_t& outputs) {
    const auto params = reader.getMLOperationParameters(mlType, opSet, op);
    if (params.size() == 0u) {
        return false;
    }
    const std::uint16_t net = static_cast<std::uint16_t>(params[0]);
    const std::uint16_t numLayers = reader.getNeuralNetworkLayerCount(net);
    if (numLayers == 0u) {
        return false;
    }
    outputs = reader.getNeuralNetworkLayerBiases(net, static_cast<std::uint16_t>(numLayers - 1u)).size();
    return true;
}

std::size_t mlpOutputRowsAtLod(const dna::Reader& reader,
                               std::uint16_t mlType,
                               std::uint16_t opSet,
                               std::uint16_t op,
                               std::uint16_t lod,
                               std::size_t fallback) {
    const auto params = reader.getMLOperationParameters(mlType, opSet, op);
    if (params.size() == 0u) {
        return fallback;
    }
    std::size_t produced = fallback;
    numMLPOutputsOf(reader, mlType, opSet, op, produced);
    const std::size_t ceiling = std::min(fallback, produced);
    const std::uint16_t numLODs = reader.getLODCount();
    const std::uint16_t numLayers = reader.getNeuralNetworkLayerCount(static_cast<std::uint16_t>(params[0]));
    const std::size_t span = static_cast<std::size_t>(numLayers) * static_cast<std::size_t>(numLODs);
    if (numLayers == 0u || params.size() - 1u < span) {
        return ceiling;
    }
    const std::size_t rows = params[1u + static_cast<std::size_t>(numLayers - 1u) * numLODs + lod];
    return std::min(rows, ceiling);
}

bool countsMLOperation(const dna::MachineLearnedBehaviorExtReader& reader,
                       std::uint16_t mlType,
                       std::uint16_t opSet,
                       std::uint16_t op) {
    return opSet < reader.getMLOperationSetCount(mlType) && op < reader.getMLOperationCount(mlType, opSet);
}

bool firstMLPDependencyOf(const dna::Reader& reader,
                          std::uint16_t mlType,
                          std::uint16_t opSet,
                          std::uint16_t op,
                          std::uint16_t& mlpSet,
                          std::uint16_t& mlpOp) {
    bool found = false;
    visitMLPDependencies(reader, mlType, opSet, op, [&](std::size_t, std::uint16_t depSet, std::uint16_t depOp, bool producer) {
        if (producer && !found) {
            mlpSet = depSet;
            mlpOp = depOp;
            found = true;
        }
    });
    return found;
}

std::uint32_t scatterConcatenationOffset(const dna::Reader& reader, std::uint16_t mlType, std::uint16_t opSet, std::uint16_t op) {
    std::uint16_t mlpSet = 0;
    std::uint16_t mlpOp = 0;
    if (!firstMLPDependencyOf(reader, mlType, opSet, op, mlpSet, mlpOp)) {
        return 0u;
    }
    std::uint32_t offset = 0;
    visitConcatenatedScatters(reader, mlType, mlpSet, mlpOp, [&](std::uint16_t set, std::uint16_t scatter, std::uint32_t at) {
        if (set == opSet && scatter == op) {
            offset = at;
        }
    });
    return offset;
}

std::size_t scatterOutputsAtLod(const dna::Reader& reader,
                                std::uint16_t mlType,
                                std::uint16_t opSet,
                                std::uint16_t op,
                                std::uint32_t offset,
                                std::uint16_t lod,
                                std::size_t numOutputs) {
    std::uint16_t mlpSet = 0;
    std::uint16_t mlpOp = 0;
    if (!firstMLPDependencyOf(reader, mlType, opSet, op, mlpSet, mlpOp)) {
        return numOutputs;
    }
    const std::size_t rows = mlpOutputRowsAtLod(reader, mlType, mlpSet, mlpOp, lod, offset + numOutputs);
    return rows > offset ? std::min(rows - offset, numOutputs) : 0u;
}

bool numControlsGate(const dna::Reader& reader) {
    const std::uint32_t total = static_cast<std::uint32_t>(reader.getRawControlCount()) + reader.getPSDCount() +
                                reader.getMLControlCount() + reader.getRBFPoseControlCount();
    if (total <= kRuntimeControlSpan) {
        return true;
    }
    std::fprintf(stderr,
                 "importDNABytes: %u raw, %u PSD, %u ML and %u RBF controls are %u together, past the %u "
                 "the runtime's 16-bit control index spans; the import refuses\n",
                 static_cast<unsigned>(reader.getRawControlCount()),
                 static_cast<unsigned>(reader.getPSDCount()),
                 static_cast<unsigned>(reader.getMLControlCount()),
                 static_cast<unsigned>(reader.getRBFPoseControlCount()),
                 static_cast<unsigned>(total),
                 static_cast<unsigned>(kRuntimeControlSpan));
    return false;
}

bool numControlsGate(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    const std::size_t raw = rawControlOrderOf(fragment, Format::DNA, alloc).size();
    const std::size_t psd = psdControlOrderOf(fragment, Format::DNA, alloc).size();
    const std::size_t ml = mlControlOrderOf(fragment, Format::DNA, alloc).size();
    const std::size_t rbf = rbfControlOrderOf(fragment, Format::DNA, alloc).size();
    const std::size_t total = raw + psd + ml + rbf;
    if (total <= kRuntimeControlSpan) {
        return true;
    }
    std::fprintf(stderr,
                 "exportDNAStream: %llu raw, %llu PSD, %llu ML and %llu RBF controls are %llu together, "
                 "past the %u the runtime's 16-bit control index spans; the export refuses\n",
                 static_cast<unsigned long long>(raw),
                 static_cast<unsigned long long>(psd),
                 static_cast<unsigned long long>(ml),
                 static_cast<unsigned long long>(rbf),
                 static_cast<unsigned long long>(total),
                 static_cast<unsigned>(kRuntimeControlSpan));
    return false;
}

ControlOwnerLods computeControlOwnerLods(const dna::Reader& reader, const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numLODs = reader.getLODCount();
    const std::uint16_t numRaws = reader.getRawControlCount();
    const std::uint16_t numGUIs = reader.getGUIControlCount();
    const std::uint16_t numPSDs = reader.getPSDCount();
    const std::uint16_t numMLs = reader.getMLControlCount();
    const std::uint16_t numRBFs = reader.getRBFPoseControlCount();
    // Under numControlsGate the runtime indices fit 16 bits; the span is
    // formed in 32 so the arrays below size from the sum, never its wrap.
    const std::uint16_t psdBase = numRaws;
    const std::uint16_t mlBase = static_cast<std::uint16_t>(numRaws + numPSDs);
    const std::uint16_t rbfBase = static_cast<std::uint16_t>(mlBase + numMLs);
    const std::uint32_t total = static_cast<std::uint32_t>(rbfBase) + numRBFs;

    // active[b] = coarsest LOD at which runtime-buffer index b is referenced.
    pma::Vector<std::int32_t> active(total, -1, alloc);
    // ML controls some network or scatter writes: one no prefix ever
    // computes and nothing reads takes the chunk that states no LOD, not
    // chunk 0 - the
    // export derives a network's rows from its outputs' activity.
    pma::Vector<std::uint8_t> mlWritten(total, std::uint8_t{0}, alloc);
    auto advance = [&](std::uint16_t b, std::int32_t L) {
        if (b < total && L > active[b]) {
            active[b] = L;
        }
    };
    // A network or scatter writes an ML control alone: the import leaves an
    // output naming another kind out (buildScatterGroup), so it writes and
    // places nothing.
    auto writesMLControl = [&](std::uint32_t b) { return b >= mlBase && b < rbfBase; };

    const LODPrefixTables lodPrefixTables{reader};
    // Joint groups: a column is live at the coarsest LOD the group has any
    // row (exact - the delta matrix truncates rows per LOD, keeps every column).
    const std::uint16_t numJgs = reader.getJointGroupCount();
    for (std::uint16_t g = 0; g < numJgs; ++g) {
        const auto lods = reader.getJointGroupLODs(g);
        std::int32_t maxL = -1;
        for (std::uint16_t L = 0; L < numLODs && L < lods.size(); ++L) {
            if (lods[L] > 0) {
                maxL = static_cast<std::int32_t>(L);
            }
        }
        if (maxL < 0) {
            continue;
        }
        const auto inputs = reader.getJointGroupInputIndices(g);
        for (std::size_t c = 0; c < inputs.size(); ++c) {
            advance(inputs[c], maxL);
        }
    }

    // A blend-shape channel's driver - the control of the last row a prefix
    // lists naming the channel - is live where the channel is: down to the
    // coarsest LOD listing it. The driver of a channel no LOD lists is lifted
    // with the controls of the solvers no LOD lists.
    auto unlistedChannelDrivers = impl::makeVec<std::uint16_t>(alloc);
    {
        const auto ins = reader.getBlendShapeChannelInputIndices();
        const auto outs = reader.getBlendShapeChannelOutputIndices();
        const auto lods = lodPrefixTables.blendShapeChannels();
        const std::size_t listedRows = (numLODs != 0u && lods.size() != 0u) ? lods[0] : std::size_t{0};
        const std::size_t rows = std::min(listedRows, std::min(ins.size(), outs.size()));
        pma::Vector<std::int32_t> channelLod(reader.getBlendShapeChannelCount(), static_cast<std::int32_t>(numLODs), alloc);
        for (std::uint16_t L = 0; L < numLODs; ++L) {
            for (const auto channel : reader.getBlendShapeChannelIndicesForLOD(L)) {
                if (channel >= channelLod.size()) {
                    channelLod.resize(static_cast<std::size_t>(channel) + 1u, static_cast<std::int32_t>(numLODs));
                }
                channelLod[channel] = static_cast<std::int32_t>(L);
            }
        }
        pma::Vector<std::int32_t> driver(channelLod.size(), -1, alloc);
        for (std::size_t k = 0; k < rows; ++k) {
            if (outs[k] < driver.size() && ins[k] < total) {
                driver[outs[k]] = static_cast<std::int32_t>(ins[k]);
            }
        }
        for (std::size_t channel = 0; channel < driver.size(); ++channel) {
            if (driver[channel] < 0) {
                continue;
            }
            if (channelLod[channel] < static_cast<std::int32_t>(numLODs)) {
                advance(static_cast<std::uint16_t>(driver[channel]), channelLod[channel]);
            } else {
                unlistedChannelDrivers.push_back(static_cast<std::uint16_t>(driver[channel]));
            }
        }
    }

    // Animated-map mappings: row k is live at LOD L iff k < numRowsPerLOD[L]; the
    // input control is live at the coarsest such LOD.
    {
        const auto ins = reader.getAnimatedMapInputIndices();
        const auto lods = lodPrefixTables.animatedMaps();
        for (std::size_t k = 0; k < ins.size(); ++k) {
            std::int32_t maxL = -1;
            for (std::uint16_t L = 0; L < numLODs && L < lods.size(); ++L) {
                if (k < lods[L]) {
                    maxL = static_cast<std::int32_t>(L);
                }
            }
            if (maxL >= 0) {
                advance(ins[k], maxL);
            }
        }
    }

    // An MLP truncated to a row prefix at a LOD writes only that prefix of
    // its outputs there: the tail outputs are not live at that LOD. The
    // prefix is read off the ext MLP op driving the net; DNA3 keeps it as
    // the outputs' owner placement (the export re-derives the row counts
    // from it).
    auto rowsOpOfNet = impl::makeHashed<impl::KeyIndexMap>(alloc);
    auto mlpOpTypes = impl::makeVec<std::uint16_t>(alloc);
    auto mlpOpSets = impl::makeVec<std::uint16_t>(alloc);
    auto mlpOpIndices = impl::makeVec<std::uint16_t>(alloc);
    for (std::uint16_t T = 0; T < reader.getMLTypeCount(); ++T) {
        for (std::uint16_t S = 0; S < reader.getMLOperationSetCount(T); ++S) {
            for (std::uint16_t o = 0; o < reader.getMLOperationCount(T, S); ++o) {
                if (reader.getMLOperationType(T, S, o) != dna::MachineLearnedBehaviorOperationType::MLP) {
                    continue;
                }
                const auto params = reader.getMLOperationParameters(T, S, o);
                if (params.size() > 1u) {
                    const std::uint64_t net = static_cast<std::uint16_t>(params[0]);
                    const std::uint32_t index = static_cast<std::uint32_t>(mlpOpTypes.size());
                    rowsOpOfNet.emplace(net, index);
                    mlpOpTypes.push_back(T);
                    mlpOpSets.push_back(S);
                    mlpOpIndices.push_back(o);
                }
            }
        }
    }

    // ML nets: controls are live wherever the net runs (conservative), the
    // outputs up to the net's row prefix at that LOD.
    for (std::uint16_t L = 0; L < numLODs; ++L) {
        const auto nets = reader.getNeuralNetworkIndicesForLOD(L);
        for (std::size_t n = 0; n < nets.size(); ++n) {
            const std::uint16_t net = nets[n];
            const auto in = reader.getNeuralNetworkInputIndices(net);
            for (std::size_t c = 0; c < in.size(); ++c) {
                advance(in[c], static_cast<std::int32_t>(L));
            }
            const auto out = reader.getNeuralNetworkOutputIndices(net);
            const auto rowsOp = rowsOpOfNet.find(net);
            const std::size_t live = rowsOp == rowsOpOfNet.end() ? out.size()
                                                                 : mlpOutputRowsAtLod(reader,
                                                                                      mlpOpTypes[rowsOp->second],
                                                                                      mlpOpSets[rowsOp->second],
                                                                                      mlpOpIndices[rowsOp->second],
                                                                                      L,
                                                                                      out.size());
            for (std::size_t c = 0; c < out.size(); ++c) {
                if (!writesMLControl(out[c])) {
                    continue;
                }
                mlWritten[out[c]] = 1u;
                if (c < live) {
                    advance(out[c], static_cast<std::int32_t>(L));
                }
            }
        }
    }

    // Ext ML ops: scatter outputs (up to the row prefix the Scatter's MLP
    // computes there) are live wherever their op is active, and a gather's
    // inputs wherever the import lists the gather - where it or an MLP
    // depending on it is listed and a row of the chain it feeds is
    // computed - read here off the reader's lists, so a listing repaired
    // for a row count of zero places the inputs where the gather row sits;
    // one repaired because a row lands on no resident joint, a gather stored
    // coarser than its listing, and one of a dependency cycle or feeding one,
    // leave them to the rehome pass.
    // Legacy rigs mirror this through the net lists above; pure ext rigs
    // have EMPTY legacy lists, so without this pass every ext-op-fed
    // control would default to chunk 0 (and LOD filtering would shed
    // identities that coarser gather/scatter rows still reference).
    // `computesAt` is (set, op) -> per LOD whether a listed scatter computes
    // an output of its own, a listed MLP a row it states - any, under a mesh
    // region, where the import keeps the listing, whatever its parameters -
    // and any other op whether an op reading it does where it is listed, a
    // gather wherever, or, with no op reading it, whether it is listed.
    const std::uint16_t numNets = reader.getNeuralNetworkCount();
    pma::Vector<std::uint8_t> netMasked(numNets, std::uint8_t{0}, alloc);
    for (std::uint16_t m = 0; m < reader.getMeshCount(); ++m) {
        for (std::uint16_t r = 0; r < reader.getMeshRegionCount(m); ++r) {
            for (const auto net : reader.getNeuralNetworkIndicesForMeshRegion(m, r)) {
                if (net < numNets) {
                    netMasked[net] = 1u;
                }
            }
        }
    }
    for (std::uint16_t T = 0; T < reader.getMLTypeCount(); ++T) {
        const std::uint16_t numSets = reader.getMLOperationSetCount(T);
        auto computesAt = impl::makeVec<pma::Vector<pma::Vector<std::uint8_t>>>(alloc);
        computesAt.resize(numSets);
        // (set, scatter op) -> per LOD the outputs the scatter writes.
        auto outputsAt = impl::makeVec<pma::Vector<pma::Vector<std::size_t>>>(alloc);
        outputsAt.resize(numSets);
        auto listedAt = impl::makeVec<pma::Vector<pma::Vector<std::uint8_t>>>(alloc);
        listedAt.resize(numSets);
        for (std::uint16_t S = 0; S < numSets; ++S) {
            listedAt[S].resize(reader.getMLOperationCount(T, S));
            for (auto& lods : listedAt[S]) {
                lods.assign(numLODs, std::uint8_t{0});
            }
            for (std::uint16_t L = 0; L < numLODs; ++L) {
                for (const auto o : reader.getMLOperationIndicesForLOD(T, S, L)) {
                    if (o < listedAt[S].size()) {
                        listedAt[S][o][L] = 1u;
                    }
                }
            }
        }
        // Whether an op's `computesAt` is its own statement, not its readers'.
        const auto ownStatement = [&](std::uint16_t S, std::uint16_t o) {
            const auto opType = reader.getMLOperationType(T, S, o);
            const auto params = reader.getMLOperationParameters(T, S, o);
            return opType == dna::MachineLearnedBehaviorOperationType::Scatter ||
                   (opType == dna::MachineLearnedBehaviorOperationType::MLP &&
                    (params.size() > 1u || (params.size() == 1u && params[0] < numNets && netMasked[params[0]] != 0u)));
        };
        // Whether any op names (set, op) among its dependencies.
        auto read = impl::makeVec<pma::Vector<std::uint8_t>>(alloc);
        read.resize(numSets);
        for (std::uint16_t S = 0; S < numSets; ++S) {
            read[S].assign(reader.getMLOperationCount(T, S), std::uint8_t{0});
        }
        for (std::uint16_t RS = 0; RS < numSets; ++RS) {
            for (std::uint16_t RO = 0; RO < reader.getMLOperationCount(T, RS); ++RO) {
                visitStoredMLDependencies(reader, T, RS, RO, [&](std::uint16_t depSet, std::uint16_t depOp) {
                    if (depSet < numSets && depOp < read[depSet].size()) {
                        read[depSet][depOp] = 1u;
                    }
                });
            }
        }
        for (std::uint16_t S = 0; S < numSets; ++S) {
            const std::uint16_t numOps = reader.getMLOperationCount(T, S);
            computesAt[S].resize(numOps);
            outputsAt[S].resize(numOps);
            for (std::uint16_t o = 0; o < numOps; ++o) {
                const auto opType = reader.getMLOperationType(T, S, o);
                const auto params = reader.getMLOperationParameters(T, S, o);
                if (read[S][o] != 0u) {
                    computesAt[S][o].assign(numLODs, std::uint8_t{0});
                } else {
                    computesAt[S][o] = listedAt[S][o];
                }
                if (!ownStatement(S, o)) {
                    continue;
                }
                const bool masked =
                    opType == dna::MachineLearnedBehaviorOperationType::MLP && params[0] < numNets && netMasked[params[0]] != 0u;
                if (opType == dna::MachineLearnedBehaviorOperationType::Scatter) {
                    outputsAt[S][o].resize(numLODs);
                    const std::uint32_t offset = scatterConcatenationOffset(reader, T, S, o);
                    for (std::uint16_t L = 0; L < numLODs; ++L) {
                        outputsAt[S][o][L] = scatterOutputsAtLod(reader, T, S, o, offset, L, params.size());
                    }
                }
                for (std::uint16_t L = 0; L < numLODs; ++L) {
                    const std::size_t rows = opType == dna::MachineLearnedBehaviorOperationType::Scatter
                                                 ? outputsAt[S][o][L]
                                                 : mlpOutputRowsAtLod(reader, T, S, o, L, kMLOutputPositionSpan);
                    computesAt[S][o][L] = listedAt[S][o][L] != 0u && (masked || rows != 0u) ? 1u : 0u;
                }
            }
        }
        // An op raises the ops it reads in a turn over the LODs
        // [lod, lodEnd). The sweep gives every op one over all LODs; an op
        // raised where the sweep is at it or past it has one more over each
        // span of LODs raised, so the turns number the ops and the raised
        // spans, not their product.
        struct Turn {
            std::uint16_t set;
            std::uint16_t op;
            std::uint16_t lod;
            std::uint16_t lodEnd;
        };
        auto pending = impl::makeVec<Turn>(alloc);
        std::uint16_t sweepSet = numSets;
        std::uint16_t sweepOp = 0;
        const auto raiseRead = [&](const Turn& turn) {
            visitStoredMLDependencies(reader, T, turn.set, turn.op, [&](std::uint16_t readSet, std::uint16_t readOp) {
                if (!countsMLOperation(reader, T, readSet, readOp) || ownStatement(readSet, readOp)) {
                    return;
                }
                const bool gather =
                    reader.getMLOperationType(T, readSet, readOp) == dna::MachineLearnedBehaviorOperationType::Gather;
                const bool ahead = readSet < sweepSet || (readSet == sweepSet && readOp > sweepOp);
                // Whether the LOD before L was raised into the Turn at the back.
                bool inSpan = false;
                for (std::uint16_t L = turn.lod; L < turn.lodEnd; ++L) {
                    const bool raise = computesAt[turn.set][turn.op][L] != 0u && computesAt[readSet][readOp][L] == 0u &&
                                       (gather || listedAt[readSet][readOp][L] != 0u);
                    if (!raise) {
                        inSpan = false;
                        continue;
                    }
                    computesAt[readSet][readOp][L] = 1u;
                    if (ahead) {
                        continue;
                    }
                    if (inSpan) {
                        pending.back().lodEnd = static_cast<std::uint16_t>(L + 1u);
                    } else {
                        pending.push_back(Turn{readSet, readOp, L, static_cast<std::uint16_t>(L + 1u)});
                    }
                    inSpan = true;
                }
            });
        };
        // Last set first: a chain read in set order raises only ops ahead of the sweep.
        while (sweepSet-- > 0u) {
            for (sweepOp = 0; sweepOp < reader.getMLOperationCount(T, sweepSet); ++sweepOp) {
                pending.push_back(Turn{sweepSet, sweepOp, 0u, numLODs});
                while (!pending.empty()) {
                    const Turn turn = pending.back();
                    pending.pop_back();
                    raiseRead(turn);
                }
            }
        }
        for (std::uint16_t S = 0; S < numSets; ++S) {
            for (std::uint16_t L = 0; L < numLODs; ++L) {
                const auto ops = reader.getMLOperationIndicesForLOD(T, S, L);
                for (std::size_t k = 0; k < ops.size(); ++k) {
                    const std::uint16_t o = ops[k];
                    if (o >= computesAt[S].size()) {
                        continue;
                    }
                    const auto opType = reader.getMLOperationType(T, S, o);
                    if (opType != dna::MachineLearnedBehaviorOperationType::Scatter && computesAt[S][o][L] == 0u) {
                        continue;
                    }
                    if (opType == dna::MachineLearnedBehaviorOperationType::MLP) {
                        const auto depSets = reader.getMLOperationDependencyOperationSetIndices(T, S, o);
                        const auto depOps = reader.getMLOperationDependencyOperationIndices(T, S, o);
                        const std::size_t deps = std::min(depSets.size(), depOps.size());
                        for (std::size_t d = 0; d < deps; ++d) {
                            if (!countsMLOperation(reader, T, depSets[d], depOps[d]) ||
                                reader.getMLOperationType(T, depSets[d], depOps[d]) !=
                                    dna::MachineLearnedBehaviorOperationType::Gather) {
                                continue;
                            }
                            const auto inputs = reader.getMLOperationParameters(T, depSets[d], depOps[d]);
                            for (std::size_t c = 0; c < inputs.size(); ++c) {
                                advance(static_cast<std::uint16_t>(inputs[c]), static_cast<std::int32_t>(L));
                            }
                        }
                        continue;
                    }
                    if (opType != dna::MachineLearnedBehaviorOperationType::Gather &&
                        opType != dna::MachineLearnedBehaviorOperationType::Scatter) {
                        continue;  // WeightedSum params carry no control indices
                    }
                    const auto params = reader.getMLOperationParameters(T, S, o);
                    const bool scatter = opType == dna::MachineLearnedBehaviorOperationType::Scatter;
                    const std::size_t live = scatter ? outputsAt[S][o][L] : params.size();
                    for (std::size_t c = 0; c < params.size(); ++c) {
                        if (scatter && !writesMLControl(params[c])) {
                            continue;
                        }
                        if (scatter) {
                            mlWritten[params[c]] = 1u;
                        }
                        if (c < live) {
                            advance(static_cast<std::uint16_t>(params[c]), static_cast<std::int32_t>(L));
                        }
                    }
                }
            }
        }
    }

    // RBF: raw drivers and pose in/out controls live at each active solver LOD.
    for (std::uint16_t L = 0; L < numLODs; ++L) {
        const auto solvers = reader.getRBFSolverIndicesForLOD(L);
        for (std::size_t s = 0; s < solvers.size(); ++s) {
            const std::uint16_t solver = solvers[s];
            const auto raws = reader.getRBFSolverRawControlIndices(solver);
            for (std::size_t c = 0; c < raws.size(); ++c) {
                advance(raws[c], static_cast<std::int32_t>(L));
            }
            const auto poses = reader.getRBFSolverPoseIndices(solver);
            for (std::size_t p = 0; p < poses.size(); ++p) {
                const std::uint16_t pose = poses[p];
                const auto pin = reader.getRBFPoseInputControlIndices(pose);
                for (std::size_t c = 0; c < pin.size(); ++c) {
                    advance(pin[c], static_cast<std::int32_t>(L));
                }
                const auto pout = reader.getRBFPoseOutputControlIndices(pose);
                for (std::size_t c = 0; c < pout.size(); ++c) {
                    advance(pout[c], static_cast<std::int32_t>(L));
                }
            }
        }
    }

    // PSD transitivity: a live PSD output pulls its input columns to at least
    // its LOD, PSD->PSD chains included (active only rises).
    auto psdInputs = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);
    psdInputs.resize(numPSDs);
    {
        const auto rows = reader.getPSDRowIndices();
        const auto cols = reader.getPSDColumnIndices();
        const std::size_t n = std::min(rows.size(), cols.size());
        for (std::size_t k = 0; k < n; ++k) {
            const std::uint16_t rowIdx = rows[k];
            if (rowIdx >= psdBase && rowIdx < mlBase) {
                psdInputs[static_cast<std::size_t>(rowIdx - psdBase)].push_back(cols[k]);
            }
        }
    }
    // Coarsest chunk first: a PSD control pulls its inputs into the chunk
    // whose LODs end where its own do, and one pulled into a chunk joins that
    // chunk's list behind the control that pulled it.
    auto psdAtChunk = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);
    psdAtChunk.resize(numLODs);
    for (std::uint16_t s = 0; s < numPSDs; ++s) {
        const std::int32_t L = active[static_cast<std::size_t>(psdBase + s)];
        if (L >= 0) {
            psdAtChunk[static_cast<std::size_t>(L)].push_back(s);
        }
    }
    const auto pullInputs = [&](std::uint16_t s, std::int32_t L) {
        for (const auto col : psdInputs[s]) {
            if (col < total && active[col] < L) {
                active[col] = L;
                if (col >= psdBase && col < mlBase) {
                    psdAtChunk[static_cast<std::size_t>(L)].push_back(static_cast<std::uint16_t>(col - psdBase));
                }
            }
        }
    };
    for (std::int32_t L = static_cast<std::int32_t>(numLODs); L-- > 0;) {
        const auto& atChunk = psdAtChunk[static_cast<std::size_t>(L)];
        for (std::size_t next = 0; next < atChunk.size(); ++next) {
            pullInputs(atChunk[next], L);
        }
    }

    // Controls referenced ONLY by solvers absent from every LOD list and by
    // channels no LOD lists follow them to the chunk that states no LOD, and
    // the inputs of a PSD control lifted there follow it: a chunk-0 default
    // would let a LOD filter shed the control identity while the unlisted pose
    // rows, cells and PSD inputs referencing it survive. Runs last and only
    // lifts otherwise-unreferenced controls - real activity from any other
    // consumer wins.
    {
        const std::uint16_t numSolvers = reader.getRBFSolverCount();
        pma::Vector<std::uint8_t> listed(numSolvers, 0u, alloc);
        for (std::uint16_t L = 0; L < numLODs; ++L) {
            const auto solvers = reader.getRBFSolverIndicesForLOD(L);
            for (std::size_t sIdx = 0; sIdx < solvers.size(); ++sIdx) {
                if (solvers[sIdx] < numSolvers) {
                    listed[solvers[sIdx]] = 1u;
                }
            }
        }
        auto lifted = impl::makeVec<std::uint16_t>(alloc);
        auto liftToNoLOD = [&](std::uint16_t b) {
            if (b < total && active[b] < 0) {
                active[b] = static_cast<std::int32_t>(numLODs);
                lifted.push_back(b);
            }
        };
        for (std::uint16_t solver = 0; solver < numSolvers; ++solver) {
            if (listed[solver] != 0u) {
                continue;
            }
            const auto raws = reader.getRBFSolverRawControlIndices(solver);
            for (std::size_t c = 0; c < raws.size(); ++c) {
                liftToNoLOD(raws[c]);
            }
            const auto poses = reader.getRBFSolverPoseIndices(solver);
            for (std::size_t p = 0; p < poses.size(); ++p) {
                const std::uint16_t pose = poses[p];
                const auto pin = reader.getRBFPoseInputControlIndices(pose);
                for (std::size_t c = 0; c < pin.size(); ++c) {
                    liftToNoLOD(pin[c]);
                }
                const auto pout = reader.getRBFPoseOutputControlIndices(pose);
                for (std::size_t c = 0; c < pout.size(); ++c) {
                    liftToNoLOD(pout[c]);
                }
            }
        }
        for (const auto driver : unlistedChannelDrivers) {
            liftToNoLOD(driver);
        }
        // Grows while walked: a lifted input may be a PSD control itself.
        for (std::size_t next = 0; next < lifted.size(); ++next) {
            const std::uint16_t b = lifted[next];
            if (b < psdBase || b >= mlBase) {
                continue;
            }
            const auto& inputs = psdInputs[static_cast<std::size_t>(b - psdBase)];
            for (std::size_t c = 0; c < inputs.size(); ++c) {
                liftToNoLOD(inputs[c]);
            }
        }
        // A PSD control left on the axis - one nothing names takes chunk 0 -
        // reads its inputs there: a lifted one comes back to chunk 0, the
        // inputs lifted with it behind it. A rig of no LOD has its chunk of
        // no LOD at chunk 0 and nothing above it to come back.
        auto returned = impl::makeVec<std::uint16_t>(alloc);
        const auto readOnAxis = [&](std::uint16_t s) {
            for (const auto col : psdInputs[s]) {
                if (col < total && active[col] == static_cast<std::int32_t>(numLODs)) {
                    active[col] = 0;
                    if (col >= psdBase && col < mlBase) {
                        returned.push_back(static_cast<std::uint16_t>(col - psdBase));
                    }
                }
            }
        };
        for (std::uint16_t s = 0; numLODs != 0u && s < numPSDs; ++s) {
            if (active[static_cast<std::size_t>(psdBase + s)] != static_cast<std::int32_t>(numLODs)) {
                readOnAxis(s);
            }
        }
        for (std::size_t next = 0; next < returned.size(); ++next) {
            readOnAxis(returned[next]);
        }
    }

    for (std::uint16_t i = 0; i < numMLs; ++i) {
        const std::size_t b = static_cast<std::size_t>(mlBase + i);
        if (mlWritten[b] != 0u && active[b] < 0) {
            active[b] = static_cast<std::int32_t>(numLODs);
        }
    }

    ControlOwnerLods owners{alloc};
    auto splitFlavor = [&](std::uint16_t base, std::uint16_t numControls) {
        // A control none of these consumers names takes chunk 0: the walk
        // models the LOD-partitioned consumers only, and a control they do
        // not name is still read by expressions, gui mappings and the
        // runtime at every LOD.
        pma::Vector<std::uint16_t> v(numControls, 0u, alloc);
        for (std::uint16_t i = 0; i < numControls; ++i) {
            const std::int32_t a = active[static_cast<std::size_t>(base + i)];
            v[i] = a < 0 ? 0u : static_cast<std::uint16_t>(a);
        }
        return v;
    };
    owners.raw = splitFlavor(0u, numRaws);
    owners.psd = splitFlavor(psdBase, numPSDs);
    owners.ml = splitFlavor(mlBase, numMLs);
    owners.rbf = splitFlavor(rbfBase, numRBFs);

    // GUI owner derives from the raw controls each GUI control drives.
    owners.gui.assign(numGUIs, 0u);
    {
        const auto gins = reader.getGUIToRawInputIndices();
        const auto gouts = reader.getGUIToRawOutputIndices();
        const std::size_t n = std::min(gins.size(), gouts.size());
        pma::Vector<std::int32_t> guiActive(numGUIs, -1, alloc);
        for (std::size_t k = 0; k < n; ++k) {
            const std::uint16_t gi = gins[k];
            const std::uint16_t ri = gouts[k];
            if (gi < numGUIs && ri < total && active[ri] > guiActive[gi]) {
                guiActive[gi] = active[ri];
            }
        }
        for (std::uint16_t i = 0; i < numGUIs; ++i) {
            owners.gui[i] = guiActive[i] < 0 ? 0u : static_cast<std::uint16_t>(guiActive[i]);
        }
    }

    owners.mlOutput.assign(numMLs, std::uint8_t{0});
    for (std::uint16_t net = 0; net < reader.getNeuralNetworkCount(); ++net) {
        for (const auto output : reader.getNeuralNetworkOutputIndices(net)) {
            if (writesMLControl(output)) {
                owners.mlOutput[static_cast<std::size_t>(output - mlBase)] = 1u;
            }
        }
    }
    for (std::uint16_t T = 0; T < reader.getMLTypeCount(); ++T) {
        for (std::uint16_t S = 0; S < reader.getMLOperationSetCount(T); ++S) {
            for (std::uint16_t o = 0; o < reader.getMLOperationCount(T, S); ++o) {
                if (reader.getMLOperationType(T, S, o) != dna::MachineLearnedBehaviorOperationType::Scatter) {
                    continue;
                }
                for (const auto output : reader.getMLOperationParameters(T, S, o)) {
                    if (writesMLControl(output)) {
                        owners.mlOutput[static_cast<std::size_t>(output - mlBase)] = 1u;
                    }
                }
            }
        }
    }
    return owners;
}

pma::Vector<std::uint8_t> deadSharedPoseOutputsOf(const dna::Reader& reader,
                                                  const dna3::Fragment& fragment,
                                                  Report& report,
                                                  const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numRBFs = reader.getRBFPoseControlCount();
    pma::Vector<std::uint8_t> dead(numRBFs, std::uint8_t{0}, alloc);
    if (numRBFs == 0u) {
        return dead;
    }
    const std::uint16_t rbfBase =
        static_cast<std::uint16_t>(reader.getRawControlCount() + reader.getPSDCount() + reader.getMLControlCount());
    auto rbfSlotOf = [&](std::uint16_t rt) -> std::size_t {
        return rt >= rbfBase && static_cast<std::uint16_t>(rt - rbfBase) < numRBFs ? static_cast<std::size_t>(rt - rbfBase)
                                                                                   : static_cast<std::size_t>(numRBFs);
    };
    const std::uint16_t numPoses = reader.getRBFPoseCount();
    const std::uint16_t numSolvers = reader.getRBFSolverCount();
    auto writes = [&](std::uint16_t solver, std::size_t slot) {
        const auto poses = reader.getRBFSolverPoseIndices(solver);
        for (std::size_t p = 0; p < poses.size(); ++p) {
            if (poses[p] >= numPoses) {
                continue;
            }
            for (const auto rt : reader.getRBFPoseOutputControlIndices(poses[p])) {
                if (rbfSlotOf(rt) == slot) {
                    return true;
                }
            }
        }
        return false;
    };
    const std::uint16_t kNoWriter = 0xFFFFu;
    pma::Vector<std::uint16_t> writer(numRBFs, kNoWriter, alloc);
    pma::Vector<std::uint8_t> shared(numRBFs, std::uint8_t{0}, alloc);
    for (std::uint16_t solver = 0; solver < numSolvers; ++solver) {
        const auto poses = reader.getRBFSolverPoseIndices(solver);
        for (std::size_t p = 0; p < poses.size(); ++p) {
            if (poses[p] >= numPoses) {
                continue;
            }
            for (const auto rt : reader.getRBFPoseOutputControlIndices(poses[p])) {
                const std::size_t slot = rbfSlotOf(rt);
                if (slot == numRBFs) {
                    continue;
                }
                if (writer[slot] == kNoWriter) {
                    writer[slot] = solver;
                } else if (writer[slot] != solver) {
                    shared[slot] = 1u;
                }
            }
        }
    }
    bool anyShared = false;
    for (std::size_t slot = 0; slot < numRBFs; ++slot) {
        anyShared = anyShared || shared[slot] != 0u;
    }
    if (!anyShared) {
        return dead;
    }

    pma::Vector<std::uint8_t> readSlots(numRBFs, std::uint8_t{0}, alloc);
    auto markRead = [&](av::ConstArrayView<std::uint16_t> indices) {
        for (const auto rt : indices) {
            const std::size_t slot = rbfSlotOf(rt);
            if (slot < numRBFs) {
                readSlots[slot] = 1u;
            }
        }
    };
    markRead(reader.getPSDColumnIndices());
    for (std::uint16_t n = 0; n < reader.getNeuralNetworkCount(); ++n) {
        markRead(reader.getNeuralNetworkInputIndices(n));
    }
    for (std::uint16_t T = 0; T < reader.getMLTypeCount(); ++T) {
        for (std::uint16_t S = 0; S < reader.getMLOperationSetCount(T); ++S) {
            for (std::uint16_t O = 0; O < reader.getMLOperationCount(T, S); ++O) {
                if (reader.getMLOperationType(T, S, O) == dna::MachineLearnedBehaviorOperationType::Gather) {
                    for (const auto rt : reader.getMLOperationParameters(T, S, O)) {
                        if (rt <= 0xFFFFu) {
                            const std::size_t slot = rbfSlotOf(static_cast<std::uint16_t>(rt));
                            if (slot < numRBFs) {
                                readSlots[slot] = 1u;
                            }
                        }
                    }
                }
            }
        }
    }
    for (std::uint16_t g = 0; g < reader.getJointGroupCount(); ++g) {
        markRead(reader.getJointGroupInputIndices(g));
    }
    markRead(reader.getBlendShapeChannelInputIndices());
    markRead(reader.getAnimatedMapInputIndices());
    for (std::uint16_t t = 0; t < reader.getTwistCount(); ++t) {
        markRead(reader.getTwistInputControlIndices(t));
    }
    for (std::uint16_t s = 0; s < reader.getSwingCount(); ++s) {
        markRead(reader.getSwingInputControlIndices(s));
    }
    for (std::uint16_t solver = 0; solver < numSolvers; ++solver) {
        markRead(reader.getRBFSolverRawControlIndices(solver));
    }
    for (std::uint16_t p = 0; p < numPoses; ++p) {
        markRead(reader.getRBFPoseInputControlIndices(p));
    }
    const auto carried =
        gatherNameToPidAcrossLods([&](std::uint32_t L) { return fragment.rbfControls(L); }, chunkSpanOf(fragment), alloc);

    bool anyDead = false;
    for (std::uint16_t slot = 0; slot < numRBFs; ++slot) {
        if (shared[slot] == 0u) {
            continue;
        }
        const auto name = reader.getRBFPoseControlName(slot);
        const bool carriedByName = carried.count(impl::makeString(name.data(), name.size(), alloc)) != 0u;
        dead[slot] = (readSlots[slot] == 0u && !carriedByName) ? 1u : 0u;
        anyDead = anyDead || dead[slot] != 0u;
    }
    if (anyDead) {
        // One walk over every solver's pose list gathers each emptied
        // control's writers in solver order; a pose a solver lists twice,
        // or that writes the control through two outputs, is named once.
        pma::Vector<impl::String> writers(numRBFs, impl::makeString(alloc), alloc);
        pma::Vector<std::uint16_t> listedBy(numPoses, kNoWriter, alloc);
        pma::Vector<std::uint32_t> namedAt(numRBFs, 0u, alloc);
        std::uint32_t visit = 0;
        for (std::uint16_t solver = 0; solver < numSolvers; ++solver) {
            const auto poses = reader.getRBFSolverPoseIndices(solver);
            for (std::size_t p = 0; p < poses.size(); ++p) {
                if (poses[p] >= numPoses || listedBy[poses[p]] == solver) {
                    continue;
                }
                listedBy[poses[p]] = solver;
                ++visit;
                for (const auto rt : reader.getRBFPoseOutputControlIndices(poses[p])) {
                    const std::size_t slot = rbfSlotOf(rt);
                    if (slot == numRBFs || dead[slot] == 0u || namedAt[slot] == visit) {
                        continue;
                    }
                    namedAt[slot] = visit;
                    auto& note = writers[slot];
                    const auto poseName = reader.getRBFPoseName(poses[p]);
                    const auto solverName = reader.getRBFSolverName(solver);
                    char part[64];
                    std::snprintf(part, sizeof(part), "%spose %u (", note.empty() ? " " : ", ", static_cast<unsigned>(poses[p]));
                    note += part;
                    note.append(poseName.data(), poseName.size());
                    std::snprintf(part, sizeof(part), ") of solver %u (", static_cast<unsigned>(solver));
                    note += part;
                    note.append(solverName.data(), solverName.size());
                    note += ")";
                }
            }
        }
        for (std::uint16_t slot = 0; slot < numRBFs; ++slot) {
            if (dead[slot] == 0u) {
                continue;
            }
            char head[64];
            const int headLength = std::snprintf(head, sizeof(head), "rbfControls: control %u (", static_cast<unsigned>(slot));
            auto note = impl::makeString(head, static_cast<std::size_t>(headLength), alloc);
            const auto name = reader.getRBFPoseControlName(slot);
            note.append(name.data(), name.size());
            note += ") is written by";
            note += writers[slot];
            note += " and read by nothing; two solvers writing one control is dna3algo's RBFSolverOutputDuplicate Error, so "
                    "the import empties it: its output edges leave every pose's row and the control is not authored";
            addNote(report, Report::Code::RBFControlWrittenBySeveralSolversUnread, note.c_str());
        }
    }
    // The controls that stay are one entry, each named with its writers.
    auto kept = impl::makeString(alloc);
    std::size_t keptLength = 0;
    for (std::uint16_t slot = 0; slot < numRBFs; ++slot) {
        if (shared[slot] == 0u || dead[slot] != 0u) {
            continue;
        }
        const auto name = reader.getRBFPoseControlName(slot);
        char part[64];
        std::snprintf(part, sizeof(part), "%sRBF control %u (", keptLength == 0u ? "" : "; ", static_cast<unsigned>(slot));
        kept += part;
        kept.append(name.data(), name.size());
        kept += ") is written by solvers";
        for (std::uint16_t solver = 0; solver < numSolvers; ++solver) {
            if (writes(solver, slot)) {
                const auto solverName = reader.getRBFSolverName(solver);
                std::snprintf(part, sizeof(part), " %u (", static_cast<unsigned>(solver));
                kept += part;
                kept.append(solverName.data(), solverName.size());
                kept += ")";
            }
        }
        kept += readSlots[slot] != 0u ? " and read" : " and already carried by the fragment";
        ++keptLength;
    }
    if (keptLength != 0u) {
        char head[96];
        std::snprintf(head, sizeof(head), "rbfControls: malformed DNA - %zu control(s) kept as DNA states: ", keptLength);
        auto note = impl::makeString(head, std::strlen(head), alloc);
        note += kept;
        note += " - dna3algo::validate's RBFSolverOutputDuplicate";
        addNote(report, Report::Code::RBFControlWrittenBySeveralSolvers, note.c_str());
    }
    return dead;
}

namespace {

// placeAtOwnerLod over the ML controls an ML network names as an output.
template<class ViewFn, class ConstViewFn>
bool placeMLOutputControls(const PidVec& pids,
                           const pma::Vector<std::uint16_t>& ownerLods,
                           const pma::Vector<std::uint8_t>& mlOutput,
                           n2io::UnitId span,
                           ViewFn getView,
                           ConstViewFn getConstView) {
    for (std::size_t i = 0; i < pids.size() && i < ownerLods.size() && i < mlOutput.size(); ++i) {
        if (mlOutput[i] != 0u && !placeAtOwnerLod(pids[i], ownerLods[i], span, getView, getConstView)) {
            return false;
        }
    }
    return true;
}

}  // namespace

bool dnaControlIdentitiesToDNA3(const dna::Reader& reader,
                                const LegacyMLControlRoles& roles,
                                const ControlOwnerLods& owners,
                                const pma::Vector<std::uint8_t>& deadPoseOutputs,
                                dna3::Fragment& fragment,
                                const pma::PolyAllocator<char>& alloc) {
    const std::uint16_t numLODs = reader.getLODCount();
    const dna3::Fragment& cfrag = fragment;
    // Import-as-merge: resolve-or-mint per flavour in DNA-index order (a
    // first import mints everything, pid.ordinal() == DNA control index; a
    // merge pairs the existing rows and mints only entities the first
    // importer lacked), then record the enumeration - it IS the
    // DNA-index -> pid mapping every later pass and the DNA export use.
    // PSD controls are nameless in DNA, so they pair by k-th occurrence.
    auto rawPids = impl::makeVec<n2io::PersistentId>(alloc);
    const bool rawPidsAssigned = upsertPerLodObjectsByOwner(
        cfrag,
        dna3::objects::RawControl,
        numLODs,
        reader.getRawControlCount(),
        owners.raw,
        [&](std::uint16_t i) { return reader.getRawControlName(i); },
        [&](std::uint16_t L) { return fragment.rawControls(L); },
        [&](std::uint32_t L) { return cfrag.rawControls(L); },
        /*matchByName=*/true,
        rawPids,
        alloc);
    if (!rawPidsAssigned) {
        return passRefused("dnaControlIdentitiesToDNA3", "assigning the raw control ids");
    }
    auto guiPids = impl::makeVec<n2io::PersistentId>(alloc);
    const bool guiPidsAssigned = upsertPerLodObjectsByOwner(
        cfrag,
        dna3::objects::GUIControl,
        numLODs,
        reader.getGUIControlCount(),
        owners.gui,
        [&](std::uint16_t i) { return reader.getGUIControlName(i); },
        [&](std::uint16_t L) { return fragment.guiControls(L); },
        [&](std::uint32_t L) { return cfrag.guiControls(L); },
        /*matchByName=*/true,
        guiPids,
        alloc);
    if (!guiPidsAssigned) {
        return passRefused("dnaControlIdentitiesToDNA3", "assigning the GUI control ids");
    }
    auto psdPids = impl::makeVec<n2io::PersistentId>(alloc);
    const bool psdPidsAssigned = upsertPerLodObjectsByOwner(
        cfrag,
        dna3::objects::PSDControl,
        numLODs,
        reader.getPSDCount(),
        owners.psd,
        [&](std::uint16_t) { return av::StringView{}; },
        [&](std::uint16_t L) { return fragment.psdControls(L); },
        [&](std::uint32_t L) { return cfrag.psdControls(L); },
        /*matchByName=*/false,
        psdPids,
        alloc);
    if (!psdPidsAssigned) {
        return passRefused("dnaControlIdentitiesToDNA3", "assigning the PSD control ids");
    }
    // DNA's ML list spans the legacy index space: a fused control (a
    // TransformScatter output) keeps its slot as a null id so every other
    // control's runtime-buffer index survives.
    auto mlPids = impl::makeVec<n2io::PersistentId>(alloc);
    {
        const std::uint16_t numMLs = reader.getMLControlCount();
        const auto fused = fusedMLControlsOf(reader, roles, cfrag, alloc);
        auto kept = impl::makeVec<std::uint16_t>(alloc);
        auto keptOwners = impl::makeVec<std::uint16_t>(alloc);
        for (std::uint16_t i = 0; i < numMLs; ++i) {
            if (i < fused.size() && fused[i] != 0u) {
                continue;
            }
            kept.push_back(i);
            keptOwners.push_back(i < owners.ml.size() ? owners.ml[i] : static_cast<std::uint16_t>(0u));
        }
        auto keptPids = impl::makeVec<n2io::PersistentId>(alloc);
        const bool keptPidsAssigned = upsertPerLodObjectsByOwner(
            cfrag,
            dna3::objects::MLControl,
            numLODs,
            static_cast<std::uint16_t>(kept.size()),
            keptOwners,
            [&](std::uint16_t k) { return reader.getMLControlName(kept[k]); },
            [&](std::uint16_t L) { return fragment.mlControls(L); },
            [&](std::uint32_t L) { return cfrag.mlControls(L); },
            /*matchByName=*/true,
            keptPids,
            alloc);
        if (!keptPidsAssigned) {
            return passRefused("dnaControlIdentitiesToDNA3", "assigning the ML control ids");
        }
        mlPids.assign(numMLs, n2io::PersistentId{});
        for (std::size_t k = 0; k < kept.size() && k < keptPids.size(); ++k) {
            mlPids[kept[k]] = keptPids[k];
        }
    }
    auto rbfPids = impl::makeVec<n2io::PersistentId>(alloc);
    {
        const std::uint16_t numRBFs = reader.getRBFPoseControlCount();
        auto kept = impl::makeVec<std::uint16_t>(alloc);
        auto keptOwners = impl::makeVec<std::uint16_t>(alloc);
        for (std::uint16_t i = 0; i < numRBFs; ++i) {
            if (i < deadPoseOutputs.size() && deadPoseOutputs[i] != 0u) {
                continue;
            }
            kept.push_back(i);
            keptOwners.push_back(i < owners.rbf.size() ? owners.rbf[i] : static_cast<std::uint16_t>(0u));
        }
        auto keptPids = impl::makeVec<n2io::PersistentId>(alloc);
        const bool keptPidsAssigned = upsertPerLodObjectsByOwner(
            cfrag,
            dna3::objects::RBFControl,
            numLODs,
            static_cast<std::uint16_t>(kept.size()),
            keptOwners,
            [&](std::uint16_t k) { return reader.getRBFPoseControlName(kept[k]); },
            [&](std::uint16_t L) { return fragment.rbfControls(L); },
            [&](std::uint32_t L) { return cfrag.rbfControls(L); },
            /*matchByName=*/true,
            keptPids,
            alloc);
        if (!keptPidsAssigned) {
            return passRefused("dnaControlIdentitiesToDNA3", "assigning the RBF control ids");
        }
        rbfPids.assign(numRBFs, n2io::PersistentId{});
        for (std::size_t k = 0; k < kept.size() && k < keptPids.size(); ++k) {
            rbfPids[kept[k]] = keptPids[k];
        }
    }
    {
        const bool placed = placeMLOutputControls(
            mlPids,
            owners.ml,
            owners.mlOutput,
            chunkSpanOf(cfrag),
            [&](std::uint16_t L) { return fragment.mlControls(L); },
            [&](std::uint32_t L) { return cfrag.mlControls(L); });
        if (!placed) {
            return passRefused("dnaControlIdentitiesToDNA3", "moving a control an ML network writes to its owner LOD");
        }
    }
    if (recordFormatOrder(fragment, Format::DNA, dna3::objects::GUIControl, guiPids) == n2io::kInvalidSlot) {
        return passRefused("dnaControlIdentitiesToDNA3", "recording DNA's GUI control order");
    }
    if (recordFormatOrder(fragment, Format::DNA, dna3::objects::RawControl, rawPids) == n2io::kInvalidSlot) {
        return passRefused("dnaControlIdentitiesToDNA3", "recording DNA's raw control order");
    }
    if (recordFormatOrder(fragment, Format::DNA, dna3::objects::PSDControl, psdPids) == n2io::kInvalidSlot) {
        return passRefused("dnaControlIdentitiesToDNA3", "recording DNA's PSD control order");
    }
    if (recordFormatOrder(fragment, Format::DNA, dna3::objects::MLControl, mlPids) == n2io::kInvalidSlot) {
        return passRefused("dnaControlIdentitiesToDNA3", "recording DNA's ML control order");
    }
    if (recordFormatOrder(fragment, Format::DNA, dna3::objects::RBFControl, rbfPids) == n2io::kInvalidSlot) {
        return passRefused("dnaControlIdentitiesToDNA3", "recording DNA's RBF control order");
    }
    return true;
}

bool dnaBehaviorToDNA3(const dna::BehaviorReader& reader,
                       const dna::DefinitionReader& defReader,
                       dna3::Fragment& fragment,
                       std::uint16_t numLODs,
                       Report& report,
                       const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH

    // Read-only lookups go through the const view: the mutable typed accessors
    // auto-create units, stranding empty units at every queried LOD.
    const dna3::Fragment& cfrag = fragment;
    const LODPrefixTables lodPrefixTables{reader};
    // DNA's control lists (index == DNA control index); the behaviour
    // columns index the runtime control buffer [raw | psd | ml | rbf], which
    // they resolve whatever a control's owner LOD.
    const auto guiPids = guiControlOrderOf(cfrag, Format::DNA, alloc);
    const auto rawPids = rawControlOrderOf(cfrag, Format::DNA, alloc);
    const auto psdPids = psdControlOrderOf(cfrag, Format::DNA, alloc);
    const auto mlPids = mlControlOrderOf(cfrag, Format::DNA, alloc);
    const auto rbfPids = rbfControlOrderOf(cfrag, Format::DNA, alloc);
    // GUI-to-Raw: one mapping per fragment, authored only for stated entries
    // (an empty set would only make a consumer compile a step for nothing).
    // A first importer's mapping must hold exactly the entries DNA states,
    // those of one raw control in order, and is then DNA's too (recorded
    // under DNA so the DNA export selects it); a disagreeing mapping aborts
    // the import, as does a first RDF importer that stated no entries when
    // DNA states some. From empty, DNA authors the mapping at slot 0 (DNA has
    // no per-mapping label; the slot's name stays empty). Either way the
    // entries are restated as DNA lists them.
    {
        const auto ins = reader.getGUIToRawInputIndices();
        const auto outs = reader.getGUIToRawOutputIndices();
        const auto froms = reader.getGUIToRawFromValues();
        const auto tos = reader.getGUIToRawToValues();
        const auto slopes = reader.getGUIToRawSlopeValues();
        const auto cuts = reader.getGUIToRawCutValues();
        const std::size_t numTuples = ins.size();
        auto stated = impl::makeVec<dna3::GUIToRawMapping>(alloc);
        stated.reserve(numTuples);
        impl::DroppedIndices swapped;
        for (std::size_t k = 0; k < numTuples; ++k) {
            dna3::GUIToRawMapping row{};
            const std::uint16_t gi = ins[k];
            const std::uint16_t ri = (k < outs.size()) ? outs[k] : static_cast<std::uint16_t>(0);
            row.guiControlId = (gi < guiPids.size()) ? guiPids[gi] : n2io::PersistentId{};
            row.rawControlId = (ri < rawPids.size()) ? rawPids[ri] : n2io::PersistentId{};
            if (setBand(&row, (k < froms.size()) ? froms[k] : 0.0f, (k < tos.size()) ? tos[k] : 0.0f)) {
                swapped.add(k);
            }
            row.slope = (k < slopes.size()) ? slopes[k] : 0.0f;
            row.cut = (k < cuts.size()) ? cuts[k] : 0.0f;
            stated.push_back(row);
        }

        auto cfg = impl::makeVec<n2io::PersistentId>(alloc);
        const auto stored = cfrag.guis();
        // A null control is one DNA's lists do not number either: the export
        // writes no entry naming one (legacyGUIToRawListOf).
        auto unnumbered = unnumberedObjects(cfrag, Format::DNA, kGUIToRawControlTypes, alloc);
        const n2io::PersistentId none{};
        unnumbered[none] = 0u;
        if (stored.ids().length() != 0u) {
            const n2io::PersistentId mapping = stored.ids()[0];
            const auto record = impl::numberedGUIToRawEntriesOf(cfrag, mapping, unnumbered, alloc);
            if (!impl::sameGUIToRawEntries(record, stated, alloc)) {
                std::fprintf(stderr,
                             "dnaBehaviorToDNA3: merge aborted - DNA's GUI-to-raw mapping (%zu entries) disagrees with the "
                             "already-imported rig's record (%zu entries); the pair is not a lossless match\n",
                             numTuples,
                             record.size());
                return false;
            }
            cfg.push_back(mapping);
            if (recordFormatOrder(fragment, Format::DNA, dna3::objects::GUI, cfg) == n2io::kInvalidSlot) {
                return passRefused("dnaBehaviorToDNA3", "recording the GUI-to-raw record");
            }
            if (!impl::stateGUIToRawEntries(fragment, mapping, stated, unnumbered, alloc)) {
                return passRefused("dnaBehaviorToDNA3", "restating the GUI-to-raw record's entries");
            }
        } else if (numTuples != 0u) {
            if (formatAuthored(cfrag, Format::RDF)) {
                std::fprintf(stderr,
                             "dnaBehaviorToDNA3: merge aborted - DNA's GUI-to-raw mapping (%zu entries) disagrees with the "
                             "already-imported rig's record (0 entries); the pair is not a lossless match\n",
                             numTuples);
                return false;
            }
            if (!fragment.guis().ids().resize(1u)) {
                return passRefused("dnaBehaviorToDNA3", "assigning the GUI-to-raw record's id");
            }
            if (!fragment.guis().names().resize(1u)) {
                return passRefused("dnaBehaviorToDNA3", "authoring the GUI-to-raw record's name");
            }
            cfg.push_back(cfrag.guis().ids()[0]);
            if (recordFormatOrder(fragment, Format::DNA, dna3::objects::GUI, cfg) == n2io::kInvalidSlot) {
                return passRefused("dnaBehaviorToDNA3", "recording the GUI-to-raw record");
            }
            if (!impl::stateGUIToRawEntries(fragment, cfg[0], stated, unnumbered, alloc)) {
                return passRefused("dnaBehaviorToDNA3", "authoring the GUI-to-raw record's entries");
            }
        }
        reportBandsStatedReversed(report, "guiToRawMapping", swapped);
    }

    // PSDs: DNA's triplets (rowIdx, colIdx, value) group by row in
    // first-seen order; each group is the net of the PSD control the row
    // names (numRawControls + psdSlot) and lands in the control's
    // inputControlIds / multipliers, the groups' order recorded as the DNA
    // objects::PSDNet enumeration the DNA export emits the triplets by. A
    // first importer's control carrying inputs is DNA's net too and must
    // state DNA's inputs in order and DNA's multipliers; a control carrying
    // inputs no DNA row states aborts the import. The control stays in the
    // first importer's chunk.
    {
        auto dnaNetControls = impl::makeVec<n2io::PersistentId>(alloc);
        const std::uint16_t numPSDs = reader.getPSDCount();
        const std::uint16_t numRawControls = reader.getRawControlCount();
        const auto psdRowIndices = reader.getPSDRowIndices();
        const auto psdColIndices = reader.getPSDColumnIndices();
        const auto psdValuesArr = reader.getPSDValues();
        const std::size_t numTriplets = std::min(psdRowIndices.size(), std::min(psdColIndices.size(), psdValuesArr.size()));
        const std::uint16_t mlRangeStart = static_cast<std::uint16_t>(numRawControls + numPSDs);
        const std::uint16_t mlRangeEnd = static_cast<std::uint16_t>(mlRangeStart + mlPids.size());
        const std::uint16_t rbfRangeEnd = static_cast<std::uint16_t>(mlRangeEnd + rbfPids.size());
        const auto controlOfColumn = [&](std::uint16_t colIdx) {
            n2io::PersistentId pid{};
            if (colIdx < numRawControls) {
                if (colIdx < rawPids.size())
                    pid = rawPids[colIdx];
            } else if (colIdx < mlRangeStart) {
                const std::uint16_t psdColSlot = static_cast<std::uint16_t>(colIdx - numRawControls);
                if (psdColSlot < psdPids.size())
                    pid = psdPids[psdColSlot];
            } else if (colIdx < mlRangeEnd) {
                const std::uint16_t mlSlot = static_cast<std::uint16_t>(colIdx - mlRangeStart);
                if (mlSlot < mlPids.size())
                    pid = mlPids[mlSlot];
            } else if (colIdx < rbfRangeEnd) {
                const std::uint16_t rbfSlot = static_cast<std::uint16_t>(colIdx - mlRangeEnd);
                if (rbfSlot < rbfPids.size())
                    pid = rbfPids[rbfSlot];
            }
            return pid;
        };

        if (numPSDs != 0u) {
            auto nets = impl::makeVec<PSDInputs>(alloc);
            auto unresolved = impl::makeVec<impl::DroppedIndices>(alloc);
            auto netToPsdSlot = impl::makeVec<std::uint16_t>(alloc);
            pma::Vector<std::int32_t> psdSlotToNet(numPSDs, -1, alloc);
            for (std::size_t k = 0; k < numTriplets; ++k) {
                const std::uint16_t psdSlot = static_cast<std::uint16_t>(psdRowIndices[k] - numRawControls);
                if (psdSlot >= numPSDs)
                    continue;
                if (psdSlotToNet[psdSlot] < 0) {
                    psdSlotToNet[psdSlot] = static_cast<std::int32_t>(netToPsdSlot.size());
                    netToPsdSlot.push_back(psdSlot);
                    nets.emplace_back();
                    unresolved.emplace_back();
                }
                const auto netSlot = static_cast<std::size_t>(psdSlotToNet[psdSlot]);
                auto& net = nets[netSlot];
                const auto input = controlOfColumn(psdColIndices[k]);
                if (input == n2io::PersistentId{}) {
                    unresolved[netSlot].add(net.inputs.size());
                }
                net.inputs.push_back(input);
                net.multipliers.push_back(psdValuesArr[k]);
            }
            const std::size_t numNets = netToPsdSlot.size();
            for (std::size_t netSlot = 0; netSlot < numNets; ++netSlot) {
                const std::uint16_t psdSlot = netToPsdSlot[netSlot];
                dnaNetControls.push_back(psdSlot < psdPids.size() ? psdPids[psdSlot] : n2io::PersistentId{});
                if (dnaNetControls.back() == n2io::PersistentId{}) {
                    char note[160];
                    std::snprintf(note,
                                  sizeof(note),
                                  "DNA PSD row %u names no PSD control of the rig; its %zu triplet(s) are dropped",
                                  static_cast<unsigned>(numRawControls + psdSlot),
                                  nets[netSlot].inputs.size());
                    addNote(report, Report::Code::PSDRowNamesNoPSDControl, note);
                } else if (unresolved[netSlot].numIndices != 0u) {
                    char note[192];
                    std::snprintf(note,
                                  sizeof(note),
                                  "DNA PSD row %u: %zu input(s) %zu..%zu name a column no control of the rig answers to; "
                                  "stored null, absent from the DNA export",
                                  static_cast<unsigned>(numRawControls + psdSlot),
                                  unresolved[netSlot].numIndices,
                                  unresolved[netSlot].first,
                                  unresolved[netSlot].last);
                    addNote(report, Report::Code::PSDRowInputsNameNoControl, note);
                }
            }
            const auto slots = objectSlots(cfrag, dna3::objects::PSDControl, alloc);

            if (anyPSDNet(cfrag)) {
                const auto unnumbered = unnumberedObjects(cfrag, Format::DNA, kBufferControlTypes, alloc);
                auto claimed = impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, std::uint8_t>>(alloc);
                for (std::size_t netSlot = 0; netSlot < numNets; ++netSlot) {
                    const auto control = dnaNetControls[netSlot];
                    if (control == n2io::PersistentId{}) {
                        continue;
                    }
                    const auto at = slots.find(control);
                    if (at == slots.end()) {
                        std::fprintf(stderr,
                                     "dnaBehaviorToDNA3: merge aborted - DNA PSD row %u computes a PSD control the "
                                     "already-imported rig does not hold; the pair is not a lossless match\n",
                                     static_cast<unsigned>(numRawControls + netToPsdSlot[netSlot]));
                        return false;
                    }
                    const auto stored = cfrag.psdControls(at->second.unit);
                    if (psdInputControlsOf(stored, at->second.slot).length() == 0u) {
                        std::fprintf(stderr,
                                     "dnaBehaviorToDNA3: merge aborted - DNA PSD row %u computes a PSD control the "
                                     "already-imported rig states no net for; the pair is not a lossless match\n",
                                     static_cast<unsigned>(numRawControls + netToPsdSlot[netSlot]));
                        return false;
                    }
                    if (!samePSDInputs(stored, at->second.slot, nets[netSlot], unnumbered)) {
                        std::fprintf(stderr,
                                     "dnaBehaviorToDNA3: merge aborted - DNA PSD row %u states other inputs or multipliers "
                                     "than the already-imported rig's PSD control carries; the pair is not a lossless match\n",
                                     static_cast<unsigned>(numRawControls + netToPsdSlot[netSlot]));
                        return false;
                    }
                    const std::uint8_t present{1};
                    claimed.emplace(control, present);
                }
                if (!everyStoredPSDNetClaimed("dnaBehaviorToDNA3", cfrag, Format::DNA, claimed, unnumbered)) {
                    return false;
                }
            } else {
                auto netOfControl = impl::makeHashed<impl::PidIndexMap>(alloc);
                for (std::size_t netSlot = 0; netSlot < numNets; ++netSlot) {
                    if (!(dnaNetControls[netSlot] == n2io::PersistentId{})) {
                        const std::uint32_t index = static_cast<std::uint32_t>(netSlot);
                        netOfControl.emplace(dnaNetControls[netSlot], index);
                    }
                }
                const PSDInputs none{alloc};
                for (n2io::UnitId chunk = 0u; chunk < chunkSpanOf(cfrag); ++chunk) {
                    const auto ids = cfrag.psdControls(chunk).ids();
                    bool touched = false;
                    for (n2io::LengthType i = 0; i < ids.length() && !touched; ++i) {
                        touched = netOfControl.count(ids[i]) != 0u;
                    }
                    if (!touched) {
                        continue;
                    }
                    const auto rowOf = [&](n2io::LengthType i) -> const PSDInputs& {
                        const auto it = netOfControl.find(cfrag.psdControls(chunk).ids()[i]);
                        return it == netOfControl.end() ? none : nets[it->second];
                    };
                    if (!writePSDInputsColumns(fragment.psdControls(chunk), rowOf, alloc)) {
                        return passRefused("dnaBehaviorToDNA3", "authoring the PSD controls' nets");
                    }
                }
            }
        }
        if (recordFormatOrder(fragment, Format::DNA, objects::PSDNet, dnaNetControls) == n2io::kInvalidSlot) {
            return passRefused("dnaBehaviorToDNA3", "recording DNA's PSD net order");
        }
    }

    // Joint groups -> DeltaGroupIdTableUnit entries + DeltaBlockUnit
    // delta blocks. DNA convention:
    //   - group count is global; getJointGroupLODs(g)[L] is a prefix count
    //     (row r active at LOD L iff r < numGroupRowsPerLOD[L]).
    //   - output indices = jointIdx * 9 + attrSlot (3 trans + 3 rot + 3 scale).
    //   - input indices address the combined [raw | psd] runtime buffer.
    //   - values = flat numRows * numCols row-major delta matrix.
    // One group entry per DNA group in DNA group order (slot == DNA index on
    // a fresh import; a merge appends after the groups the fragment holds),
    // each block carrying the group's input order as its columns. A LOD's unit holds a
    // block only for a group with rows EXCLUSIVE to that LOD
    // ([numGroupRowsPerLOD[L+1], numGroupRowsPerLOD[L]); the coarsest LOD starts at 0),
    // partitioning the matrix disjointly; every row keeps its legacy
    // listing. Joint PIDs recover DNA-g via pid.ordinal().
    {
        const std::uint16_t numJointGroups = reader.getJointGroupCount();
        if (numJointGroups == 0u) {
            // No joint groups -> skip entirely.
        } else {
            // Joint DNA-g -> PID via the pairing (name first,
            // leftovers by ordinal) - exact on fresh imports, and correct on
            // rdf-first merges where ordinals follow RDF's enumeration.
            const auto jointGtoPid = resolveExistingPids(
                cfrag,
                Format::DNA,
                dna3::objects::Joint,
                [&](std::uint32_t L) { return cfrag.joints(L); },
                defReader.getJointCount(),
                [&](std::uint16_t i) { return defReader.getJointName(i); },
                alloc);
            const std::uint16_t numRawControls = reader.getRawControlCount();
            constexpr std::uint16_t kNumJointAttrs = 9u;  // 3 trans + 3 rot + 3 scale
            const std::uint16_t psdBase = numRawControls;
            const std::uint16_t mlBase = static_cast<std::uint16_t>(psdBase + psdPids.size());
            const std::uint16_t rbfBase = static_cast<std::uint16_t>(mlBase + mlPids.size());

            auto attrFromSlot = [](std::uint16_t s) -> dna3::JointAttribute {
                static const dna3::JointAttribute kSlotAttributes[] = {dna3::JointAttribute::TranslationX,
                                                                       dna3::JointAttribute::TranslationY,
                                                                       dna3::JointAttribute::TranslationZ,
                                                                       dna3::JointAttribute::EulerX,
                                                                       dna3::JointAttribute::EulerY,
                                                                       dna3::JointAttribute::EulerZ,
                                                                       dna3::JointAttribute::ScaleX,
                                                                       dna3::JointAttribute::ScaleY,
                                                                       dna3::JointAttribute::ScaleZ};
                return s < 9u ? kSlotAttributes[s] : dna3::JointAttribute::Invalid;
            };
            // Row r's chunk: the lowest LOD the prefix table lists it at
            // (kRowUnplaced past every prefix - active nowhere, never
            // authored).
            constexpr std::uint16_t kRowUnplaced = 0xFFFFu;
            auto rowChunks = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);
            rowChunks.reserve(numJointGroups);
            auto groupPlaced = impl::makeVec<bool>(alloc);
            groupPlaced.reserve(numJointGroups);
            for (std::uint16_t g = 0; g < numJointGroups; ++g) {
                const auto numGroupRowsPerLOD = reader.getJointGroupLODs(g);
                const auto outputs = reader.getJointGroupOutputIndices(g);
                pma::Vector<std::uint16_t> chunks(outputs.size(), kRowUnplaced, alloc);
                for (std::uint16_t L = 0; L < numLODs && L < numGroupRowsPerLOD.size(); ++L) {
                    const std::size_t listed = std::min<std::size_t>(numGroupRowsPerLOD[L], outputs.size());
                    for (std::size_t r = 0; r < listed; ++r) {
                        chunks[r] = L;
                    }
                }
                bool placed = false;
                for (std::size_t r = 0; r < chunks.size(); ++r) {
                    placed = placed || chunks[r] != kRowUnplaced;
                }
                groupPlaced.push_back(placed);
                rowChunks.push_back(std::move(chunks));
            }

            // The group entries - the import refuses a fragment holding any -
            // then each block with the group's DNA input order as its columns (requires
            // ML + RBF conversion first); a group with inputs and no row any
            // prefix lists keeps its order in a zero-row block in the chunk
            // that states no LOD: active at no LOD, it names its controls
            // from no LOD they are absent at, and a LOD load leaves it out as
            // the legacy reader under a LOD constraint drops the inputs of a
            // group with no row.
            // Refetch views around every resize; a relocation invalidates
            // stale buffers.
            if (!fragment.deltaGroups().ids().resize(numJointGroups)) {
                std::fprintf(stderr,
                             "dnaBehaviorToDNA3: assigning %u delta group id(s) refused; the import refuses\n",
                             static_cast<unsigned>(numJointGroups));
                return false;
            }
            auto groupPids = impl::makeVec<n2io::PersistentId>(alloc);
            groupPids.reserve(numJointGroups);
            for (std::uint16_t g = 0; g < numJointGroups; ++g) {
                groupPids.push_back(cfrag.deltaGroups().ids()[g]);
            }
            // A DNA input index as the control it names, by runtime buffer segment.
            const auto controlOf = [&](std::uint16_t rtIdx) {
                n2io::PersistentId pid{};
                if (rtIdx < psdBase) {
                    if (rtIdx < rawPids.size())
                        pid = rawPids[rtIdx];
                } else if (rtIdx < mlBase) {
                    const std::uint16_t s = static_cast<std::uint16_t>(rtIdx - psdBase);
                    if (s < psdPids.size())
                        pid = psdPids[s];
                } else if (rtIdx < rbfBase) {
                    const std::uint16_t s = static_cast<std::uint16_t>(rtIdx - mlBase);
                    if (s < mlPids.size())
                        pid = mlPids[s];
                } else {
                    const std::uint16_t s = static_cast<std::uint16_t>(rtIdx - rbfBase);
                    if (s < rbfPids.size())
                        pid = rbfPids[s];
                }
                return pid;
            };
            recordFormatOrder(fragment, Format::DNA, dna3::objects::DeltaGroup, groupPids);

            auto chunkRowIndices = impl::makeVec<std::uint16_t>(alloc);
            // Chunk numLODs is the chunk that states no LOD.
            for (std::uint16_t L = 0; L <= numLODs; ++L) {
                const auto orderOnly = [&](std::uint16_t g) {
                    return !groupPlaced[g] && L == numLODs && reader.getJointGroupInputIndices(g).size() != 0u;
                };
                n2io::LengthType numBlocks = 0;
                for (std::uint16_t g = 0; g < numJointGroups; ++g) {
                    const auto& chunks = rowChunks[g];
                    numBlocks += (std::find(chunks.begin(), chunks.end(), L) != chunks.end() || orderOnly(g)) ? 1u : 0u;
                }
                // The accessor creates the unit it names: the chunk that
                // states no LOD is named only for a block it holds.
                if (L == numLODs && numBlocks == 0u) {
                    continue;
                }
                // After the blocks the unit holds (a merge target's).
                n2io::LengthType block = cfrag.deltaBlocks(static_cast<std::uint32_t>(L)).blocks().length();
                if (!fragment.deltaBlocks(static_cast<std::uint32_t>(L)).blocks().resize(block + numBlocks)) {
                    return passRefused("dnaBehaviorToDNA3", "appending a LOD's delta blocks");
                }
                for (std::uint16_t g = 0; g < numJointGroups; ++g) {
                    const auto& chunks = rowChunks[g];
                    chunkRowIndices.clear();
                    for (std::size_t r = 0; r < chunks.size(); ++r) {
                        if (chunks[r] == L) {
                            chunkRowIndices.push_back(static_cast<std::uint16_t>(r));
                        }
                    }
                    const std::uint16_t chunkRows = static_cast<std::uint16_t>(chunkRowIndices.size());
                    if (chunkRows == 0u && !orderOnly(g)) {
                        continue;
                    }
                    const auto inputs = reader.getJointGroupInputIndices(g);
                    const auto outputs = reader.getJointGroupOutputIndices(g);
                    const auto values = reader.getJointGroupValues(g);
                    const std::uint16_t numCols = static_cast<std::uint16_t>(inputs.size());

                    fragment.deltaBlocks(static_cast<std::uint32_t>(L)).blocks()[block].deltaGroupId() = groupPids[g];
                    {
                        if (!fragment.deltaBlocks(static_cast<std::uint32_t>(L)).blocks()[block].jointIds().resize(chunkRows)) {
                            return passRefused("dnaBehaviorToDNA3", "shaping a delta block's joint rows");
                        }
                        auto jointIds = fragment.deltaBlocks(static_cast<std::uint32_t>(L)).blocks()[block].jointIds();
                        for (std::uint16_t k = 0; k < chunkRows; ++k) {
                            const std::uint16_t r = chunkRowIndices[k];
                            const std::uint16_t outIdx = outputs[r];
                            const std::uint16_t jointG = static_cast<std::uint16_t>(outIdx / kNumJointAttrs);
                            jointIds[k] = (jointG < jointGtoPid.size()) ? jointGtoPid[jointG] : n2io::PersistentId{};
                        }
                    }
                    {
                        if (!fragment.deltaBlocks(static_cast<std::uint32_t>(L)).blocks()[block].attributes().resize(chunkRows)) {
                            return passRefused("dnaBehaviorToDNA3", "shaping a delta block's attribute rows");
                        }
                        auto attributes = fragment.deltaBlocks(static_cast<std::uint32_t>(L)).blocks()[block].attributes();
                        for (std::uint16_t k = 0; k < chunkRows; ++k) {
                            const std::uint16_t r = chunkRowIndices[k];
                            const std::uint16_t attrSlot = static_cast<std::uint16_t>(outputs[r] % kNumJointAttrs);
                            attributes[k] = attrFromSlot(attrSlot);
                        }
                    }
                    {
                        if (!fragment.deltaBlocks(static_cast<std::uint32_t>(L)).blocks()[block].controlIds().resize(numCols)) {
                            return passRefused("dnaBehaviorToDNA3", "shaping a delta block's columns");
                        }
                        auto controlIds = fragment.deltaBlocks(static_cast<std::uint32_t>(L)).blocks()[block].controlIds();
                        for (std::uint16_t c = 0; c < numCols; ++c) {
                            controlIds[c] = controlOf(inputs[c]);
                        }
                    }
                    {
                        if (!fragment.deltaBlocks(static_cast<std::uint32_t>(L))
                                 .blocks()[block]
                                 .deltas()
                                 .resize(static_cast<n2io::LengthType>(chunkRows) * numCols)) {
                            return passRefused("dnaBehaviorToDNA3", "shaping a delta block's deltas");
                        }
                        auto deltas = fragment.deltaBlocks(static_cast<std::uint32_t>(L)).blocks()[block].deltas();
                        for (std::uint16_t k = 0; k < chunkRows; ++k) {
                            const std::uint16_t r = chunkRowIndices[k];
                            for (std::uint16_t c = 0; c < numCols; ++c) {
                                deltas[static_cast<std::uint32_t>(k) * numCols + c] =
                                    values[static_cast<std::uint32_t>(r) * numCols + c];
                            }
                        }
                    }
                    // No jointIndices authoring: the per-row jointIds carry
                    // the group's joint set and order; the legacy export
                    // derives its list from the rows.
                    ++block;
                }
            }
        }
    }

    // The control a blend-shape channel or animated-map row's input index
    // names, through DNA's control lists. Bare by the prefix tables: the
    // import cross-array gate is the single bound.
    const std::uint16_t numRaws = reader.getRawControlCount();
    const std::uint16_t numPSDs = reader.getPSDCount();
    // ML control count is not on the behavior reader; the runtime buffer's
    // ml span equals the fragment's ml control count.
    const std::uint16_t numMLs = static_cast<std::uint16_t>(mlPids.size());
    const auto controlOf = [&](std::uint16_t rtIdx) {
        if (rtIdx < numRaws) {
            return (rtIdx < rawPids.size()) ? rawPids[rtIdx] : n2io::PersistentId{};
        }
        if (rtIdx < numRaws + numPSDs) {
            const std::uint16_t psdSlot = static_cast<std::uint16_t>(rtIdx - numRaws);
            return (psdSlot < psdPids.size()) ? psdPids[psdSlot] : n2io::PersistentId{};
        }
        if (rtIdx < numRaws + numPSDs + numMLs) {
            const std::uint16_t mlSlot = static_cast<std::uint16_t>(rtIdx - numRaws - numPSDs);
            return (mlSlot < mlPids.size()) ? mlPids[mlSlot] : n2io::PersistentId{};
        }
        const std::uint16_t rbfSlot = static_cast<std::uint16_t>(rtIdx - numRaws - numPSDs - numMLs);
        return (rbfSlot < rbfPids.size()) ? rbfPids[rbfSlot] : n2io::PersistentId{};
    };

    // BlendShapeChannelBehavior: a row no prefix lists is no part of the
    // section.
    {
        const auto ins = reader.getBlendShapeChannelInputIndices();
        const auto outs = reader.getBlendShapeChannelOutputIndices();
        const auto numRowsPerLOD = lodPrefixTables.blendShapeChannels();
        const std::uint16_t numRows = (numLODs != 0u && numRowsPerLOD.size() != 0u) ? numRowsPerLOD[0] : std::uint16_t{0};
        const auto chanGtoPid = dnaBlendShapeChannelPids(defReader, cfrag, alloc);
        const auto channelSlots = objectSlots(cfrag, dna3::objects::BlendShapeChannel, alloc);
        // A channel's rows in file order: the first is computed down to the
        // lowest-detail LOD any of them is, the last states the driver, and
        // `superseded` rows ahead of it name another control than it does.
        struct ChannelRows {
            std::uint32_t first;
            std::uint32_t last;
            std::uint32_t superseded;
            std::uint32_t firstSuperseded;
        };
        constexpr std::uint32_t kNoRow = 0xFFFFFFFFu;
        pma::Vector<ChannelRows> rowsOf(chanGtoPid.size(), ChannelRows{kNoRow, kNoRow, 0u, kNoRow}, alloc);
        impl::DroppedIndices channelless;
        impl::DroppedIndices controlless;
        for (std::uint16_t i = 0; i < numRows; ++i) {
            if (outs[i] >= chanGtoPid.size() || channelSlots.count(chanGtoPid[outs[i]]) == 0u) {
                channelless.add(i);
                continue;
            }
            if (controlOf(ins[i]) == n2io::PersistentId{}) {
                controlless.add(i);
                continue;
            }
            ChannelRows& rows = rowsOf[outs[i]];
            if (rows.first == kNoRow) {
                rows.first = i;
            }
            rows.last = i;
        }
        impl::reportUnresolvedMembers(report,
                                      "blendShapeChannels",
                                      "the channels of LOD prefix table rows",
                                      channelless,
                                      " with their rows");
        impl::reportUnresolvedMembers(report,
                                      "blendShapeChannels",
                                      "the controls of LOD prefix table rows",
                                      controlless,
                                      " with their rows");
        impl::DroppedIndices repeated;
        for (std::uint16_t i = 0; i < numRows; ++i) {
            if (outs[i] >= rowsOf.size() || rowsOf[outs[i]].last == kNoRow || rowsOf[outs[i]].last == i) {
                continue;
            }
            const auto control = controlOf(ins[i]);
            if (control == n2io::PersistentId{}) {
                continue;
            }
            ChannelRows& rows = rowsOf[outs[i]];
            if (control == controlOf(ins[rows.last])) {
                repeated.add(i);
            } else if (rows.superseded++ == 0u) {
                rows.firstSuperseded = i;
            }
        }
        // The rows state every driver: a stored channel none names, the
        // DNA's own or not, is driven by none - but for one of `unnumbered`,
        // or one driven by a control of it, which the file does not state.
        const n2io::ObjectType unnumberedTypes[] = {dna3::objects::BlendShapeChannel,
                                                    dna3::objects::RawControl,
                                                    dna3::objects::PSDControl,
                                                    dna3::objects::MLControl,
                                                    dna3::objects::RBFControl};
        const auto unnumbered = unnumberedObjects(cfrag, Format::DNA, unnumberedTypes, alloc);
        // A driver is read and written in whichever chunk holds its channel:
        // each such chunk's controlIds are shaped to its ids first.
        for (n2io::UnitId chunk = 0u; chunk < cfrag.unitIdSpan(); ++chunk) {
            const auto numChannels = cfrag.blendShapeChannels(chunk).ids().length();
            if (numChannels != 0u && !fragment.blendShapeChannels(chunk).controlIds().resize(numChannels)) {
                return passRefused("dnaBehaviorToDNA3", "shaping a LOD's blend shape channel drivers");
            }
        }
        for (auto stored = channelSlots.begin(); stored != channelSlots.end(); ++stored) {
            const n2io::PersistentId driver = cfrag.blendShapeChannels(stored->second.unit).controlIds()[stored->second.slot];
            if (unnumbered.count(stored->first) == 0u && unnumbered.count(driver) == 0u) {
                fragment.blendShapeChannels(stored->second.unit).controlIds()[stored->second.slot] = n2io::PersistentId{};
            }
        }
        // The channels active at LODs past the last their rows are computed
        // at, and what the first of them states.
        impl::DroppedIndices cutShort;
        std::uint32_t cutShortActive = 0u;
        std::uint16_t cutShortComputed = 0u;
        for (std::size_t channel = 0; channel < rowsOf.size(); ++channel) {
            const ChannelRows& rows = rowsOf[channel];
            const auto stored = channelSlots.find(chanGtoPid[channel]);
            if (stored == channelSlots.end() || rows.last == kNoRow) {
                continue;
            }
            const dna3algo::ObjectSlot at = stored->second;
            fragment.blendShapeChannels(at.unit).controlIds()[at.slot] = controlOf(ins[rows.last]);
            if (rows.superseded != 0u) {
                const auto name = defReader.getBlendShapeChannelName(static_cast<std::uint16_t>(channel));
                char note[640];
                std::snprintf(note,
                              sizeof(note),
                              "blendShapeChannels: malformed DNA - %u row(s) of the LOD prefix table drive channel %zu (%.*s) "
                              "from another control than its last row: control %u of row %u is kept as the channel's driver, "
                              "the one the legacy evaluator leaves at LOD 0, and control %u of row %u, computed down to LOD %u, "
                              "is the first dropped; the source data was likely incorrect - the author appears to have wanted "
                              "one driver per LOD, which a channel's one driver cannot hold",
                              static_cast<unsigned>(rows.superseded),
                              channel,
                              impl::printedLength<64>(name.size()),
                              name.data() != nullptr ? name.data() : "",
                              static_cast<unsigned>(ins[rows.last]),
                              static_cast<unsigned>(rows.last),
                              static_cast<unsigned>(ins[rows.firstSuperseded]),
                              static_cast<unsigned>(rows.firstSuperseded),
                              static_cast<unsigned>(prefixLodOf(numRowsPerLOD, rows.firstSuperseded)));
                addNote(report, Report::Code::BlendShapeChannelDrivenFromSeveralControls, note);
            }
            const std::uint16_t computed = prefixLodOf(numRowsPerLOD, rows.first);
            if (at.unit < numLODs && computed < at.unit) {
                if (cutShort.numIndices == 0u) {
                    cutShortActive = at.unit;
                    cutShortComputed = computed;
                }
                cutShort.add(channel);
            }
        }
        if (cutShort.numIndices != 0u) {
            const auto name = defReader.getBlendShapeChannelName(static_cast<std::uint16_t>(cutShort.first));
            char note[448];
            std::snprintf(note,
                          sizeof(note),
                          "blendShapeChannels: malformed DNA - channel(s) %zu..%zu (%zu) are active at LODs their rows of the "
                          "LOD prefix table stop short of: channel %zu (%.*s) is active down to LOD %u, its rows computed down "
                          "to LOD %u; a channel is driven at every LOD it is active at, where RigLogic 4 leaves such a channel "
                          "at 0 at those LODs",
                          cutShort.first,
                          cutShort.last,
                          cutShort.numIndices,
                          cutShort.first,
                          impl::printedLength<64>(name.size()),
                          name.data() != nullptr ? name.data() : "",
                          static_cast<unsigned>(cutShortActive),
                          static_cast<unsigned>(cutShortComputed));
            addNote(report, Report::Code::BlendShapeChannelRowsShortOfListing, note);
        }
        if (repeated.numIndices != 0u) {
            char note[224];
            std::snprintf(note,
                          sizeof(note),
                          "blendShapeChannels: row(s) %zu..%zu (%zu) of the LOD prefix table state their channel's driver "
                          "once more; a channel holds its driver once, the repeats dropped",
                          repeated.first,
                          repeated.last,
                          repeated.numIndices);
            addNote(report, Report::Code::BlendShapeChannelDriverRepeated, note);
        }
    }

    // AnimatedMapBehavior: flat parallel arrays + per-LOD prefix counts; each
    // LOD owns its exclusive row chunk (same disjoint split as joint groups).
    {
        const auto ins = reader.getAnimatedMapInputIndices();
        const auto outs = reader.getAnimatedMapOutputIndices();
        const auto froms = reader.getAnimatedMapFromValues();
        const auto tos = reader.getAnimatedMapToValues();
        const auto slopes = reader.getAnimatedMapSlopeValues();
        const auto cuts = reader.getAnimatedMapCutValues();
        const auto numRowsPerLOD = lodPrefixTables.animatedMaps();
        const ChunkLODs mapChunks{cfrag, dna3::units::animatedMapMapping, alloc};
        if (!mapChunks.everyLODHasOwnerChunk()) {
            return passRefused("dnaBehaviorToDNA3", "placing the animated map rows at the chunks stating their LODs");
        }

        // DNA map g -> pid through DNA's animated map list.
        const auto mapGtoPid = animatedMapOrderOf(cfrag, Format::DNA, alloc);
        const auto mapOf = [&](std::uint16_t mapIdx) {
            return (mapIdx < mapGtoPid.size()) ? mapGtoPid[mapIdx] : n2io::PersistentId{};
        };
        // A (control, map) pair's DNA rows are its band, one row per [from,
        // to] interval: they replace the stored rows of the pair (RDF's
        // identity row), the first at the stored row's place in the order,
        // every DNA row at DNA's LOD unit, the whole in
        // mergeAnimatedMapRowOrder's order. From empty, DNA's rows are the
        // units' rows.
        n2io::LengthType numStored = 0u;
        for (n2io::UnitId chunk = 0u; chunk < chunkSpanOf(cfrag); ++chunk) {
            numStored += cfrag.animatedMapMappings(chunk).mappings().length();
        }
        impl::DroppedIndices swapped;
        if (numStored != 0u) {
            auto dnaRows = impl::makeVec<dna3::AnimatedMapMapping>(alloc);
            auto dnaKeys = impl::makeVec<AnimatedMapRowPlacement>(alloc);
            auto dnaOfKey = impl::makeHashed<impl::Map<AnimatedMapRowKey, std::uint32_t, AnimatedMapRowKeyHash>>(alloc);
            auto firstOfPair =
                impl::makeHashed<impl::Map<AnimatedMapActivation, std::uint32_t, AnimatedMapActivationHash>>(alloc);
            // DNA's order is its table's: the coarsest LOD's rows first.
            for (std::int32_t lod = static_cast<std::int32_t>(numLODs) - 1; lod >= 0; --lod) {
                const auto L = static_cast<std::uint16_t>(lod);
                const std::uint16_t rowEnd = (L < numRowsPerLOD.size()) ? numRowsPerLOD[L] : std::uint16_t{0};
                const std::uint16_t rowStart =
                    ((L + 1u) < numLODs && (L + 1u) < numRowsPerLOD.size()) ? numRowsPerLOD[L + 1u] : std::uint16_t{0};
                for (std::uint16_t i = rowStart; i < rowEnd; ++i) {
                    dna3::AnimatedMapMapping row{};
                    row.controlId = controlOf(ins[i]);
                    row.animatedMapId = mapOf(outs[i]);
                    if (setBand(&row, froms[i], tos[i])) {
                        swapped.add(i);
                    }
                    row.slope = slopes[i];
                    row.cut = cuts[i];
                    const auto key = animatedMapRowKeyOf(row);
                    const auto index = static_cast<std::uint32_t>(dnaRows.size());
                    dnaKeys.push_back(AnimatedMapRowPlacement{key, mapChunks.ownerChunkOf(L)});
                    dnaOfKey.emplace(key, index);
                    firstOfPair.emplace(key.activation, index);
                    dnaRows.push_back(row);
                }
            }
            auto storedKeys = impl::makeVec<AnimatedMapRowPlacement>(alloc);
            auto storedOfKey = impl::makeHashed<impl::Map<AnimatedMapRowKey, dna3algo::ObjectSlot, AnimatedMapRowKeyHash>>(alloc);
            auto storedSeen = impl::makeHashed<impl::Set<AnimatedMapRowKey, AnimatedMapRowKeyHash>>(alloc);
            const auto collectStored = [&](n2io::UnitId chunk) {
                const auto rows = cfrag.animatedMapMappings(chunk).mappings();
                for (n2io::LengthType r = 0; r < rows.length(); ++r) {
                    const auto key = animatedMapRowKeyOf(rows[r]);
                    if (!storedSeen.emplace(key).second) {
                        return false;
                    }
                    const auto pair = firstOfPair.find(key.activation);
                    if (pair != firstOfPair.end()) {
                        storedKeys.push_back(dnaKeys[pair->second]);
                        continue;
                    }
                    storedKeys.push_back(AnimatedMapRowPlacement{key, chunk});
                    const dna3algo::ObjectSlot slot{chunk, r};
                    storedOfKey.emplace(key, slot);
                }
                return true;
            };
            // Every stored row is collected, as every one is counted, in the
            // order mergeAnimatedMapRowOrder's gates place their units - the
            // higher unit first: a control's rows listed in any other order
            // than the gates' form a cycle.
            bool unique = true;
            for (n2io::UnitId chunk = chunkSpanOf(cfrag); unique && chunk != 0u; --chunk) {
                unique = collectStored(chunk - 1u);
            }
            if (!unique) {
                return passRefused("dnaBehaviorToDNA3",
                                   "merging onto stored animated map rows that repeat a (control, map, interval) row - "
                                   "dna3algo::validate's AnimatedMapActivationDuplicate");
            }
            const auto merged = mergeAnimatedMapRowOrder(storedKeys, dnaKeys, alloc);
            if (!merged.consistent) {
                reportAnimatedMapRowOrderConflict(report);
            }
            auto rowsOfUnit = impl::makeVec<pma::Vector<dna3::AnimatedMapMapping>>(alloc);
            rowsOfUnit.resize(mapChunks.length());
            for (std::size_t k = 0; k < merged.rows.size(); ++k) {
                const auto dna = dnaOfKey.find(merged.rows[k].key);
                const auto stored = storedOfKey.find(merged.rows[k].key);
                const dna3::AnimatedMapMapping row =
                    dna != dnaOfKey.end() ? dnaRows[dna->second]
                                          : cfrag.animatedMapMappings(stored->second.unit).mappings()[stored->second.slot];
                rowsOfUnit[merged.rows[k].unit].push_back(row);
            }
            if (!writeAnimatedMapRows(fragment, rowsOfUnit)) {
                return passRefused("dnaBehaviorToDNA3", "shaping the animated map rows");
            }
        } else {
            for (std::uint16_t L = 0; L < numLODs; ++L) {
                const std::uint16_t rowEnd = (L < numRowsPerLOD.size()) ? numRowsPerLOD[L] : std::uint16_t{0};
                const std::uint16_t rowStart =
                    ((L + 1u) < numLODs && (L + 1u) < numRowsPerLOD.size()) ? numRowsPerLOD[L + 1u] : std::uint16_t{0};
                const std::uint16_t chunkRows =
                    (rowEnd > rowStart) ? static_cast<std::uint16_t>(rowEnd - rowStart) : std::uint16_t{0};
                if (!fragment.animatedMapMappings(mapChunks.ownerChunkOf(L)).mappings().resize(chunkRows)) {
                    return passRefused("dnaBehaviorToDNA3", "shaping a LOD's animated map mappings");
                }
                auto rows = fragment.animatedMapMappings(mapChunks.ownerChunkOf(L)).mappings();
                for (std::uint16_t k = 0; k < chunkRows; ++k) {
                    const std::uint16_t i = static_cast<std::uint16_t>(rowStart + k);
                    dna3::AnimatedMapMapping row{};
                    row.controlId = controlOf(ins[i]);
                    row.animatedMapId = mapOf(outs[i]);
                    if (setBand(&row, froms[i], tos[i])) {
                        swapped.add(i);
                    }
                    row.slope = slopes[i];
                    row.cut = cuts[i];
                    rows[k] = row;
                }
            }
        }
        reportBandsStatedReversed(report, "animatedMaps", swapped);
    }
    N2IO_IGNORE_USELESS_CAST_POP
    return true;
}

ControlBufferIndex buildControlBufferIndex(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    // Flat runtime-buffer numbering [raw | psd | ml | rbf] from DNA's
    // control lists.
    ControlBufferIndex out{alloc};
    const auto raw = rawControlOrderOf(fragment, Format::DNA, alloc);
    const auto psd = psdControlOrderOf(fragment, Format::DNA, alloc);
    const auto ml = mlControlOrderOf(fragment, Format::DNA, alloc);
    const auto rbf = rbfControlOrderOf(fragment, Format::DNA, alloc);
    out.numRaws = static_cast<std::uint16_t>(raw.size());
    out.numPSDs = static_cast<std::uint16_t>(psd.size());
    out.numMLs = static_cast<std::uint16_t>(ml.size());
    out.numRBFs = static_cast<std::uint16_t>(rbf.size());
    // A null slot (a control the enumeration names and the rig does not
    // hold) keeps its number and numbers nothing.
    std::uint16_t idx = 0;
    out.pidToIdx.reserve(raw.size() + psd.size() + ml.size() + rbf.size());
    const PidVec* const flavours[] = {&raw, &psd, &ml, &rbf};
    for (const PidVec* flavour : flavours) {
        for (std::size_t i = 0; i < flavour->size(); ++i, ++idx) {
            if (!((*flavour)[i] == n2io::PersistentId{})) {
                out.pidToIdx.emplace((*flavour)[i], idx);
            }
        }
    }
    return out;
}

bool dna3BehaviorToDNA(const dna3::Fragment& fragment,
                       dna::BehaviorWriter& writer,
                       std::uint16_t finestLOD,
                       Report& report,
                       const pma::PolyAllocator<char>& alloc) {
    auto buf = impl::makeVec<char>(alloc);

    // Every control lookup gathers across all LODs (controls live once each
    // at their owner LOD).
    const std::uint16_t numLODs = resolveNumLODs(fragment);

    // GUI-to-Raw: the mapping DNA recorded (the first where no importer
    // recorded one), its entries in guiToRawEntriesOf's order.
    impl::setDNAGUIToRawList(writer, impl::exportedGUIToRawListOf(fragment, Format::DNA, report, alloc));

    // PSD triplets: the PSD controls' nets in the DNA net order (a
    // merged-in RDF rig's nets are invisible here). rowIdx = numRawControls
    // + psdSlot; a column resolves through [raw | psd | ml | rbf], so
    // ML/RBF-driven PSDs survive the round-trip.
    {
        const auto ctlBuf = buildControlBufferIndex(fragment, alloc);
        const std::uint16_t numPSDs = ctlBuf.numPSDs;
        writer.setPSDCount(numPSDs);

        const std::uint16_t numRawControls = ctlBuf.numRaws;
        const auto psdPidToIdx = pidToFormatIdx(psdControlOrderOf(fragment, Format::DNA, alloc), alloc);
        const auto slots = objectSlots(fragment, dna3::objects::PSDControl, alloc);

        auto outRows = impl::makeVec<std::uint16_t>(alloc);
        auto outCols = impl::makeVec<std::uint16_t>(alloc);
        auto outVals = impl::makeVec<float>(alloc);
        const auto order = psdNetOrderOf(fragment, Format::DNA, alloc);
        for (std::size_t g = 0; g < order.size(); ++g) {
            const auto psdIt = psdPidToIdx.find(order[g]);
            const auto at = slots.find(order[g]);
            if (psdIt == psdPidToIdx.end() || at == slots.end())
                continue;
            const std::uint16_t rowIdx = static_cast<std::uint16_t>(numRawControls + psdIt->second);
            const auto view = fragment.psdControls(at->second.unit);
            const auto inputs = psdInputControlsOf(view, at->second.slot);
            const auto mults = psdMultipliersOf(view, at->second.slot);
            const std::uint32_t cnt = static_cast<std::uint32_t>(std::min(inputs.length(), mults.length()));
            impl::DroppedIndices unnumbered;
            for (std::uint32_t t = 0; t < cnt; ++t) {
                const auto cIt = ctlBuf.pidToIdx.find(inputs[t]);
                if (cIt == ctlBuf.pidToIdx.end()) {
                    if (!(inputs[t] == n2io::PersistentId{})) {
                        unnumbered.add(t);
                    }
                    continue;
                }
                outRows.push_back(rowIdx);
                outCols.push_back(cIt->second);
                outVals.push_back(mults[t]);
            }
            impl::reportUnresolvedMembers(report,
                                          "psdControl",
                                          psdIt->second,
                                          "input controls",
                                          unnumbered,
                                          " with their multipliers",
                                          Report::Code::ReferencesNameNoExportedObject);
        }
        if (outRows.size() > kIndexListSpan) {
            std::fprintf(stderr,
                         "exportDNAStream: %llu PSD triplets, past the %u legacy DNA counts in 16 bits; the "
                         "export refuses\n",
                         static_cast<unsigned long long>(outRows.size()),
                         static_cast<unsigned>(kIndexListSpan));
            return false;
        }
        writer.setPSDRowIndices(outRows.data(), static_cast<std::uint16_t>(outRows.size()));
        writer.setPSDColumnIndices(outCols.data(), static_cast<std::uint16_t>(outCols.size()));
        writer.setPSDValues(outVals.data(), static_cast<std::uint16_t>(outVals.size()));
    }

    // Joint groups: one legacy group per delta group of the id table, in the
    // recorded DNA order (ordinal fallback; a group the order does not name
    // after the ranked ones, in slot order), its input list the join of its
    // blocks' columns deltaGroupControlIds gives.
    // Concatenating each LOD's block coarsest -> finest rebuilds DNA's full
    // row-major matrix and the per-LOD prefix counts.
    {
        const auto groupIds = fragment.deltaGroups().ids();
        const n2io::LengthType numSlots = groupIds.length();
        constexpr std::uint32_t kUnranked = 0xFFFFFFFFu;
        struct GroupRef {
            std::uint32_t rank;
            n2io::LengthType slot;
        };
        auto groupRefs = impl::makeVec<GroupRef>(alloc);
        {
            const auto rankOf = pidToFormatIdx(formatListOrder(fragment, Format::DNA, dna3::objects::DeltaGroup, alloc), alloc);
            for (n2io::LengthType s = 0; s < numSlots; ++s) {
                const auto it = rankOf.find(groupIds[s]);
                groupRefs.push_back({it != rankOf.end() ? it->second : kUnranked, s});
            }
            std::stable_sort(groupRefs.begin(), groupRefs.end(), [](const GroupRef& a, const GroupRef& b) {
                return a.rank < b.rank;
            });
        }
        const std::uint16_t numGroups = static_cast<std::uint16_t>(groupRefs.size());
        N2IO_IGNORE_USELESS_CAST_PUSH
        pma::Vector<std::uint16_t> groupOfSlot(static_cast<std::size_t>(numSlots), 0u, alloc);
        for (std::uint16_t g = 0; g < numGroups; ++g) {
            groupOfSlot[static_cast<std::size_t>(groupRefs[g].slot)] = g;
        }
        N2IO_IGNORE_USELESS_CAST_POP

        // Each group's block per LOD (kInvalidSlot: none): the first naming
        // it; a second is reported and left, as is a block naming no group.
        const n2io::LengthType blockCells = static_cast<n2io::LengthType>(numLODs) * numSlots;
        const ChunkLODs blockChunks{fragment, dna3::units::deltaBlock, alloc};
        N2IO_IGNORE_USELESS_CAST_PUSH
        pma::Vector<n2io::LengthType> blockOfGroup(static_cast<std::size_t>(blockCells), n2io::kInvalidSlot, alloc);
        N2IO_IGNORE_USELESS_CAST_POP
        for (std::int32_t L = static_cast<std::int32_t>(numLODs) - 1; L >= 0; --L) {
            const n2io::UnitId chunk = blockChunks.ownerChunkOf(static_cast<std::uint32_t>(L));
            if (chunk == ChunkLODs::kNoChunk) {
                continue;
            }
            const auto blocks = fragment.deltaBlocks(chunk).blocks();
            for (n2io::LengthType b = 0; b < blocks.length(); ++b) {
                const auto slot = groupIds.slot(blocks[b].deltaGroupId());
                if (slot >= numSlots) {
                    char note[224];
                    std::snprintf(note,
                                  sizeof(note),
                                  "behavior/delta block %u LOD %d: malformed fragment - names no delta group; not exported",
                                  static_cast<unsigned>(b),
                                  L);
                    addNote(report, Report::Code::DeltaBlockNamesNoGroup, note);
                    continue;
                }
                const n2io::LengthType cell = static_cast<n2io::LengthType>(L) * numSlots + slot;
                N2IO_IGNORE_USELESS_CAST_PUSH
                auto& blockIndex = blockOfGroup[static_cast<std::size_t>(cell)];
                N2IO_IGNORE_USELESS_CAST_POP
                if (blockIndex == n2io::kInvalidSlot) {
                    blockIndex = b;
                    continue;
                }
                char note[224];
                std::snprintf(note,
                              sizeof(note),
                              "behavior/delta group %u LOD %d: malformed fragment - a second block names the group; "
                              "exporting the first",
                              groupOfSlot[static_cast<std::size_t>(slot)],
                              L);
                addNote(report, Report::Code::DeltaGroupNamedByTwoBlocks, note);
            }
        }

        const auto ctlBuf = buildControlBufferIndex(fragment, alloc);
        const std::uint16_t numRawControls = ctlBuf.numRaws;
        const std::uint16_t numPSDControls = ctlBuf.numPSDs;
        const std::uint16_t numMLControls = ctlBuf.numMLs;
        const std::uint16_t numRBFControls = ctlBuf.numRBFs;

        // DNA joint index = DNA's joint list; a row naming a joint the list
        // does not number - a null one, one past the units the export
        // writes - is dropped with its deltas.
        const auto dgJointOrder = jointOrderOf(fragment, Format::DNA, alloc);
        const auto dgJointFmtIdx = pidToFormatIdx(dgJointOrder, alloc);
        // The joint index space the rows address.
        const std::uint32_t numJoints = static_cast<std::uint32_t>(dgJointOrder.size());

        constexpr std::uint16_t kNumJointAttrs = 9u;
        const std::uint32_t numJointRows = numJoints * kNumJointAttrs;
        if (numJointRows > kIndexListSpan) {
            std::fprintf(stderr,
                         "exportDNAStream: %llu joints need %llu joint rows, past the %u a 16-bit joint row count "
                         "spans; the export refuses\n",
                         static_cast<unsigned long long>(numJoints),
                         static_cast<unsigned long long>(numJointRows),
                         static_cast<unsigned>(kIndexListSpan));
            return false;
        }
        writer.setJointRowCount(static_cast<std::uint16_t>(numJointRows));
        // The legacy output index of a joint's attribute slot, or false past
        // kIndexListSpan: a joint the DNA order ranks past the rig's joints.
        auto jointOutputIndexOf = [&](std::uint16_t jointG, std::uint16_t slot, std::uint16_t& index) -> bool {
            const std::uint32_t wide = static_cast<std::uint32_t>(jointG) * kNumJointAttrs + slot;
            if (wide > kIndexListSpan) {
                std::fprintf(stderr,
                             "exportDNAStream: joint %u attribute slot %u has legacy output index %u, past the "
                             "%u a 16-bit output index spans; the export refuses\n",
                             static_cast<unsigned>(jointG),
                             static_cast<unsigned>(slot),
                             static_cast<unsigned>(wide),
                             static_cast<unsigned>(kIndexListSpan));
                return false;
            }
            index = static_cast<std::uint16_t>(wide);
            return true;
        };
        // Column count = full runtime control buffer [ raw | psd | ml | rbf ].
        writer.setJointColumnCount(static_cast<std::uint16_t>(numRawControls + numPSDControls + numMLControls + numRBFControls));

        // control PID -> combined-buffer index map ([raw|psd|ml|rbf]).
        const auto& ctlPidToBufferIdx = ctlBuf.pidToIdx;

        // A joint's QuaternionX..W rows export as the Euler deltas of each
        // column under the rig's conventions (an all-zero column, the
        // identity, as zero deltas); a joint carrying both rotation families
        // in one chunk has no legacy expression and refuses the export.
        const auto conventions = rotationConventionsOf(fragment);
        auto slotFromAttr = [](dna3::JointAttribute a) -> std::uint16_t {
            const std::uint16_t v = static_cast<std::uint16_t>(a);
            if (v >= static_cast<std::uint16_t>(dna3::JointAttribute::TranslationX) &&
                v <= static_cast<std::uint16_t>(dna3::JointAttribute::TranslationZ)) {
                return static_cast<std::uint16_t>(v - static_cast<std::uint16_t>(dna3::JointAttribute::TranslationX));
            }
            if (v >= static_cast<std::uint16_t>(dna3::JointAttribute::EulerX) &&
                v <= static_cast<std::uint16_t>(dna3::JointAttribute::EulerZ)) {
                return static_cast<std::uint16_t>(
                    3u + static_cast<unsigned int>(v - static_cast<std::uint16_t>(dna3::JointAttribute::EulerX)));
            }
            if (v >= static_cast<std::uint16_t>(dna3::JointAttribute::ScaleX) &&
                v <= static_cast<std::uint16_t>(dna3::JointAttribute::ScaleZ)) {
                return static_cast<std::uint16_t>(
                    6u + static_cast<unsigned int>(v - static_cast<std::uint16_t>(dna3::JointAttribute::ScaleX)));
            }
            return 0u;
        };

        impl::sizeLegacyTable<std::uint16_t>(numGroups,
                                             [&](std::uint16_t last) { writer.setJointGroupInputIndices(last, nullptr, 0u); });
        for (std::uint16_t g = 0; g < numGroups; ++g) {
            const n2io::LengthType slot = groupRefs[g].slot;
            const auto groupControlIds = deltaGroupControlIds(fragment, groupIds[slot], alloc);
            if (groupControlIds.size() > kIndexListSpan) {
                char note[224];
                std::snprintf(note,
                              sizeof(note),
                              "behavior/delta group %u: %llu columns across its blocks exceed the %u a DNA joint group "
                              "holds; the group is exported without inputs or rows",
                              g,
                              static_cast<unsigned long long>(groupControlIds.size()),
                              static_cast<unsigned>(kIndexListSpan));
                addNote(report, Report::Code::DeltaGroupColumnsExceedJointGroup, note);
                const pma::Vector<std::uint16_t> noRows(numLODs, 0u, alloc);
                const auto statedNoRows = fromFinestLOD(noRows, finestLOD);
                writer.setJointGroupInputIndices(g, nullptr, 0u);
                writer.setJointGroupOutputIndices(g, nullptr, 0u);
                writer.setJointGroupJointIndices(g, nullptr, 0u);
                writer.setJointGroupValues(g, nullptr, 0u);
                writer.setJointGroupLODs(g, statedNoRows.data(), static_cast<std::uint16_t>(statedNoRows.size()));
                continue;
            }
            // inputs (columns): combined-buffer [raw|psd|ml|rbf] indices. A
            // column naming a control the buffer does not number leaves the
            // input list with its values; a null one is the block's own entry.
            const auto numbered = [&ctlPidToBufferIdx](n2io::PersistentId control) {
                return ctlPidToBufferIdx.find(control) != ctlPidToBufferIdx.end();
            };
            auto inputIndices = impl::makeVec<std::uint16_t>(alloc);
            auto columnIds = impl::makeVec<n2io::PersistentId>(alloc);
            impl::DroppedIndices unnumberedColumns;
            for (std::size_t c = 0; c < groupControlIds.size(); ++c) {
                const auto it = ctlPidToBufferIdx.find(groupControlIds[c]);
                if (it == ctlPidToBufferIdx.end()) {
                    if (!(groupControlIds[c] == n2io::PersistentId{})) {
                        unnumberedColumns.add(c);
                    }
                    continue;
                }
                inputIndices.push_back(it->second);
                columnIds.push_back(groupControlIds[c]);
            }
            impl::reportUnresolvedMembers(report,
                                          "behavior/delta group",
                                          g,
                                          "input columns",
                                          unnumberedColumns,
                                          " with their values",
                                          Report::Code::ReferencesNameNoExportedObject);
            const std::uint16_t numCols = static_cast<std::uint16_t>(columnIds.size());
            writer.setJointGroupInputIndices(g, inputIndices.data(), numCols);

            // Concatenate each LOD's exclusive row chunk coarsest -> finest to
            // rebuild the full matrix (DNA row 0 = coarsest base). Per-LOD
            // prefix counts are the running totals of that concatenation.
            auto outputIndices = impl::makeVec<std::uint16_t>(alloc);
            auto valuesFlat = impl::makeVec<float>(alloc);
            pma::Vector<std::uint16_t> numGroupRowsPerLOD(numLODs, 0u, alloc);
            std::uint16_t accRows = 0;
            for (std::int32_t L = static_cast<std::int32_t>(numLODs) - 1; L >= 0; --L) {
                const n2io::LengthType cell = static_cast<n2io::LengthType>(L) * numSlots + slot;
                N2IO_IGNORE_USELESS_CAST_PUSH
                const auto blockIndex = blockOfGroup[static_cast<std::size_t>(cell)];
                N2IO_IGNORE_USELESS_CAST_POP
                if (blockIndex != n2io::kInvalidSlot) {
                    const auto rowg =
                        fragment.deltaBlocks(blockChunks.ownerChunkOf(static_cast<std::uint32_t>(L))).blocks()[blockIndex];
                    const auto jointIdsL = rowg.jointIds();
                    const auto attributesL = rowg.attributes();
                    const auto deltasL = rowg.deltas();
                    const auto ownL = rowg.controlIds();
                    // The block's columns land at their positions in the group's
                    // input list (the join holds each that names a control),
                    // the columns the block lacks exported zero; a null column
                    // and one repeating an earlier column of the block have no
                    // position: reported and left out. A column is sought from
                    // the position behind the last one found, around the list:
                    // a block mostly names its controls in the join's order,
                    // and the join holding a control once, where the search
                    // starts changes no position.
                    const std::uint16_t numBlockCols = static_cast<std::uint16_t>(ownL.length());
                    pma::Vector<std::uint16_t> blockColumnOf(numCols, 0xFFFFu, alloc);
                    std::uint16_t next = 0;
                    for (std::uint16_t k = 0; k < numBlockCols; ++k) {
                        const n2io::PersistentId own = ownL[k];
                        std::uint16_t position = numCols;
                        for (std::uint16_t n = 0; n < numCols && position == numCols; ++n) {
                            const std::uint32_t wrapped = static_cast<std::uint32_t>(next) + n;
                            const std::uint16_t c = static_cast<std::uint16_t>(wrapped < numCols ? wrapped : wrapped - numCols);
                            if (columnIds[c] == own && blockColumnOf[c] == 0xFFFFu) {
                                position = c;
                            }
                        }
                        if (position != numCols) {
                            blockColumnOf[position] = k;
                            next = static_cast<std::uint16_t>(position + 1u < numCols ? position + 1u : 0u);
                            continue;
                        }
                        if (!(own == n2io::PersistentId{}) && !numbered(own)) {
                            continue;
                        }
                        char note[224];
                        std::snprintf(note,
                                      sizeof(note),
                                      "behavior/delta group %u LOD %d: malformed fragment - block column %u %s; not exported",
                                      g,
                                      L,
                                      k,
                                      own == n2io::PersistentId{} ? "names no control" : "repeats an earlier column");
                        addNote(report, Report::Code::DeltaBlockColumnNullOrRepeated, note);
                    }
                    // jointIds/attributes/deltas are independently sized
                    // ragged columns and UnitLayout does not tie them
                    // together; a malformed fragment can size them apart.
                    // Export the consistent prefix (zero-fill short deltas so
                    // values stays rows*cols coherent) and REPORT - never
                    // walk one column by another's length.
                    if (jointIdsL.length() != attributesL.length()) {
                        char note[224];
                        std::snprintf(note,
                                      sizeof(note),
                                      "behavior/delta group %u LOD %d: malformed fragment - jointIds (%llu) and attributes "
                                      "(%llu) sized apart; exporting the common prefix",
                                      g,
                                      L,
                                      static_cast<unsigned long long>(jointIdsL.length()),
                                      static_cast<unsigned long long>(attributesL.length()));
                        addNote(report, Report::Code::ParallelColumnsSizedApart, note);
                    }
                    const std::uint16_t chunkRows =
                        static_cast<std::uint16_t>(std::min(jointIdsL.length(), attributesL.length()));
                    const std::uint32_t expectedDeltas = static_cast<std::uint32_t>(chunkRows) * numBlockCols;
                    if (deltasL.length() != expectedDeltas) {
                        char note[224];
                        std::snprintf(note,
                                      sizeof(note),
                                      "behavior/delta group %u LOD %d: malformed fragment - %llu deltas for %u rows x %u "
                                      "columns; normalizing to %u",
                                      g,
                                      L,
                                      static_cast<unsigned long long>(deltasL.length()),
                                      chunkRows,
                                      numBlockCols,
                                      expectedDeltas);
                        addNote(report, Report::Code::DeltaMatrixNotRowsByColumns, note);
                    }
                    const auto deltaAt = [&deltasL](std::uint32_t index) { return entryAt(deltasL, index, 0.0f); };
                    const auto cellAt = [&deltaAt, &blockColumnOf, numBlockCols](std::uint16_t k, std::uint16_t c) {
                        const auto column = blockColumnOf[c];
                        return column == 0xFFFFu ? 0.0f : deltaAt(static_cast<std::uint32_t>(k) * numBlockCols + column);
                    };
                    pma::Vector<bool> consumed(chunkRows, false, alloc);
                    std::uint16_t emitted = 0;
                    impl::DroppedIndices unnumbered;
                    for (std::uint16_t k = 0; k < chunkRows; ++k) {
                        if (consumed[k]) {
                            continue;
                        }
                        const auto joint = dgJointFmtIdx.find(jointIdsL[k]);
                        if (joint == dgJointFmtIdx.end()) {
                            unnumbered.add(k);
                            continue;
                        }
                        const std::uint16_t jointG = joint->second;
                        const bool quaternion = inFamily(attributesL[k], dna3::JointAttribute::QuaternionX, 4u);
                        if (quaternion) {
                            for (std::uint16_t r = 0; r < chunkRows; ++r) {
                                if (jointIdsL[r] == jointIdsL[k] && inFamily(attributesL[r], dna3::JointAttribute::EulerX, 3u)) {
                                    std::fprintf(stderr,
                                                 "exportDNAStream: delta group %u at LOD %d mixes Euler and "
                                                 "quaternion rotation rows of one joint; legacy DNA cannot express it\n",
                                                 g,
                                                 L);
                                    return false;
                                }
                            }
                        }
                        if (!quaternion) {
                            std::uint16_t outputIndex = 0;
                            if (!jointOutputIndexOf(jointG, slotFromAttr(attributesL[k]), outputIndex)) {
                                return false;
                            }
                            outputIndices.push_back(outputIndex);
                            for (std::uint16_t c = 0; c < numCols; ++c)
                                valuesFlat.push_back(cellAt(k, c));
                            ++emitted;
                            continue;
                        }
                        std::uint16_t componentRow[4] = {chunkRows, chunkRows, chunkRows, chunkRows};
                        for (std::uint16_t r = k; r < chunkRows; ++r) {
                            if (!(jointIdsL[r] == jointIdsL[k])) {
                                continue;
                            }
                            for (std::uint32_t c = 0; c < 4u; ++c) {
                                if (attributesL[r] == componentAttribute(dna3::JointAttribute::QuaternionX, c, 4u) &&
                                    componentRow[c] == chunkRows) {
                                    componentRow[c] = r;
                                    consumed[r] = true;
                                }
                            }
                        }
                        pma::Vector<float> eulerRows(static_cast<std::size_t>(3u * numCols), 0.0f, alloc);
                        for (std::uint16_t c = 0; c < numCols; ++c) {
                            tdm::fvec4 record{};
                            for (std::uint32_t q = 0; q < 4u; ++q) {
                                if (componentRow[q] != chunkRows) {
                                    record[q] = cellAt(componentRow[q], c);
                                }
                            }
                            tdm::fvec3 euler{};
                            if (!deltaEulerOfQuaternion(record, conventions, euler)) {
                                char note[224];
                                std::snprintf(note,
                                              sizeof(note),
                                              "behavior/delta group %u LOD %d: joint %u column %u: no Euler spelling of the "
                                              "delta re-encodes on the record's hemisphere; the decode exported",
                                              g,
                                              L,
                                              static_cast<unsigned>(jointG),
                                              static_cast<unsigned>(c));
                                addNote(report, Report::Code::DeltaEulerOffRecordHemisphere, note);
                            }
                            for (std::uint32_t q = 0; q < 3u; ++q) {
                                eulerRows[static_cast<std::size_t>(q * numCols + c)] = euler[q];
                            }
                        }
                        for (std::uint32_t q = 0; q < 3u; ++q) {
                            std::uint16_t outputIndex = 0;
                            if (!jointOutputIndexOf(jointG,
                                                    slotFromAttr(componentAttribute(dna3::JointAttribute::EulerX, q, 3u)),
                                                    outputIndex)) {
                                return false;
                            }
                            outputIndices.push_back(outputIndex);
                        }
                        valuesFlat.insert(valuesFlat.end(), eulerRows.begin(), eulerRows.end());
                        emitted = static_cast<std::uint16_t>(emitted + 3u);
                    }
                    if (unnumbered.numIndices != 0u) {
                        char subject[64];
                        std::snprintf(subject, sizeof(subject), "behavior/delta group %u LOD %d", g, L);
                        impl::reportUnresolvedMembers(report,
                                                      subject,
                                                      "rows",
                                                      unnumbered,
                                                      " with their values",
                                                      Report::Code::ReferencesNameNoExportedObject);
                    }
                    accRows = static_cast<std::uint16_t>(accRows + emitted);
                }
                numGroupRowsPerLOD[static_cast<std::uint16_t>(L)] = accRows;
            }

            // jointIndices: derived - the group's joints in delta-matrix row
            // order (first appearance). DNA3 stores no such list (the
            // per-row jointIds carry it); legacy DNA's authored order and
            // rows-less static declarations are deliberately not reproduced.
            auto jointIndicesArr = impl::makeVec<std::uint16_t>(alloc);
            {
                pma::Vector<bool> seenJoint(static_cast<std::size_t>(numJoints), false, alloc);
                for (std::size_t r = 0; r < outputIndices.size(); ++r) {
                    const std::uint16_t jG = static_cast<std::uint16_t>(outputIndices[r] / kNumJointAttrs);
                    if (jG < seenJoint.size() && !seenJoint[jG]) {
                        seenJoint[jG] = true;
                        jointIndicesArr.push_back(jG);
                    }
                }
            }

            const std::uint16_t numRowsFull = static_cast<std::uint16_t>(outputIndices.size());
            writer.setJointGroupOutputIndices(g, outputIndices.data(), numRowsFull);
            writer.setJointGroupJointIndices(g, jointIndicesArr.data(), static_cast<std::uint16_t>(jointIndicesArr.size()));
            writer.setJointGroupValues(g, valuesFlat.data(), static_cast<std::uint32_t>(valuesFlat.size()));
            const auto numStatedGroupRowsPerLOD = fromFinestLOD(numGroupRowsPerLOD, finestLOD);
            writer.setJointGroupLODs(g,
                                     numStatedGroupRowsPerLOD.data(),
                                     static_cast<std::uint16_t>(numStatedGroupRowsPerLOD.size()));
        }
    }

    // BlendShapeChannelBehavior: the per-LOD counts are the running totals
    // of the driven channels active down to each LOD. A channel no LOD lists
    // has no prefix to be computed under, and a driver the DNA does not hold
    // no input index: dropped, one Loss entry each.
    {
        const auto ctlBuf = buildControlBufferIndex(fragment, alloc);
        auto chanPidToIdx = impl::makeHashed<impl::PidIndexMap>(alloc);
        const ChunkLODs channelChunks{fragment, dna3::units::blendShapeChannelIdTable, alloc};
        {
            auto entries = impl::makeVec<n2io::PersistentId>(alloc);
            channelChunks.visitChunks([&](n2io::UnitId chunk) {
                if (!channelChunks.isOwnerChunk(chunk)) {
                    return true;
                }
                const auto ids = fragment.blendShapeChannels(chunk).ids();
                for (std::uint32_t i = 0; i < ids.length(); ++i) {
                    entries.push_back(ids[i]);
                }
                return true;
            });
            std::sort(entries.begin(), entries.end(), [](const n2io::PersistentId& a, const n2io::PersistentId& b) {
                return a.ordinal() < b.ordinal();
            });
            for (std::size_t i = 0; i < entries.size(); ++i) {
                const std::uint32_t index = static_cast<std::uint32_t>(i);
                chanPidToIdx.emplace(entries[i], index);
            }
        }

        auto ins = impl::makeVec<std::uint16_t>(alloc);
        auto outs = impl::makeVec<std::uint16_t>(alloc);
        pma::Vector<std::uint16_t> numRowsPerLOD(numLODs, 0u, alloc);
        std::uint32_t unlistedDrivers = 0u;
        std::uint32_t foreignDrivers = 0u;
        for (std::int32_t L = static_cast<std::int32_t>(numLODs); L >= 0; --L) {
            const auto channels = fragment.blendShapeChannels(channelChunks.ownerChunkOf(static_cast<std::uint32_t>(L)));
            const auto ids = channels.ids();
            const auto drivers = channels.controlIds();
            for (std::uint32_t s = 0; s < ids.length() && s < drivers.length(); ++s) {
                // The map holds every channel of the units walked.
                const auto channel = chanPidToIdx.find(ids[s]);
                if (channel == chanPidToIdx.end() || drivers[s] == n2io::PersistentId{}) {
                    continue;
                }
                if (L == static_cast<std::int32_t>(numLODs)) {
                    ++unlistedDrivers;
                    continue;
                }
                const auto control = ctlBuf.pidToIdx.find(drivers[s]);
                if (control == ctlBuf.pidToIdx.end()) {
                    ++foreignDrivers;
                    continue;
                }
                ins.push_back(control->second);
                outs.push_back(static_cast<std::uint16_t>(channel->second));
            }
            if (L < static_cast<std::int32_t>(numLODs)) {
                numRowsPerLOD[static_cast<std::uint16_t>(L)] = static_cast<std::uint16_t>(ins.size());
            }
        }
        if (unlistedDrivers != 0u) {
            char note[160];
            std::snprintf(note,
                          sizeof(note),
                          "blendShapeChannels: %u driven channel(s) no LOD lists; their drivers dropped",
                          unlistedDrivers);
            addNote(report, Report::Code::BlendShapeChannelsDrivenListedAtNoLOD, note);
        }
        if (foreignDrivers != 0u) {
            char note[160];
            std::snprintf(note,
                          sizeof(note),
                          "blendShapeChannels: %u channel(s) driven from a control the DNA does not hold; their drivers dropped",
                          foreignDrivers);
            addNote(report, Report::Code::BlendShapeChannelsDrivenFromControlNotInDNA, note);
        }
        writer.setBlendShapeChannelInputIndices(ins.data(), static_cast<std::uint16_t>(ins.size()));
        writer.setBlendShapeChannelOutputIndices(outs.data(), static_cast<std::uint16_t>(outs.size()));
        const auto numStatedRowsPerLOD = fromFinestLOD(numRowsPerLOD, finestLOD);
        writer.setBlendShapeChannelLODs(numStatedRowsPerLOD.data(), static_cast<std::uint16_t>(numStatedRowsPerLOD.size()));
    }

    // AnimatedMapBehavior: same shape + 4 extra float arrays.
    {
        const auto ctlBuf = buildControlBufferIndex(fragment, alloc);
        // DNA map index = position in the recorded DNA enumeration (ordinal
        // fallback).
        const auto mapPidToIdx = pidToFormatIdx(animatedMapOrderOf(fragment, Format::DNA, alloc), alloc);

        auto ins = impl::makeVec<std::uint16_t>(alloc);
        auto outs = impl::makeVec<std::uint16_t>(alloc);
        auto froms = impl::makeVec<float>(alloc);
        auto tos = impl::makeVec<float>(alloc);
        auto slopes = impl::makeVec<float>(alloc);
        auto cuts = impl::makeVec<float>(alloc);
        pma::Vector<std::uint16_t> numRowsPerLOD(numLODs, 0u, alloc);
        // A row driven from a control the DNA does not hold (an RDF-only
        // control) has no legacy input index, one driving a map outside the
        // DNA membership no output index: dropped, one Loss entry each.
        std::uint32_t foreignControlRows = 0u;
        std::uint32_t foreignMapRows = 0u;
        std::size_t accRows = 0u;
        const ChunkLODs mappingChunks{fragment, dna3::units::animatedMapMapping, alloc};
        for (std::int32_t L = static_cast<std::int32_t>(numLODs) - 1; L >= 0; --L) {
            const auto rowsL = fragment.animatedMapMappings(mappingChunks.ownerChunkOf(static_cast<std::uint32_t>(L))).mappings();
            // Grouped per map in DNA order, stable within a map: a merge
            // stores the rows in mergeAnimatedMapRowOrder's order, DNA writes
            // them per map; a DNA-authored unit is grouped already.
            auto order = impl::makeVec<std::uint32_t>(alloc);
            const std::uint32_t numRows = static_cast<std::uint32_t>(rowsL.length());
            pma::Vector<std::uint16_t> rankOf(numRows, std::uint16_t{0}, alloc);
            order.reserve(numRows);
            for (std::uint32_t i = 0; i < numRows; ++i) {
                const auto mIt = mapPidToIdx.find(rowsL[i].animatedMapId);
                if (mIt == mapPidToIdx.end()) {
                    ++foreignMapRows;
                    continue;
                }
                if (ctlBuf.pidToIdx.find(rowsL[i].controlId) == ctlBuf.pidToIdx.end()) {
                    ++foreignControlRows;
                    continue;
                }
                order.push_back(i);
                rankOf[i] = mIt->second;
            }
            std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) { return rankOf[a] < rankOf[b]; });
            accRows += order.size();
            // The legacy table indexes its rows as uint16; past the ceiling the
            // lengths would wrap and the export would write a truncated table.
            if (accRows > static_cast<std::size_t>(std::numeric_limits<std::uint16_t>::max())) {
                std::fprintf(stderr,
                             "dna3BehaviorToDNA: %zu animated map rows exceed the legacy table's %u-row ceiling; refusing to "
                             "export\n",
                             accRows,
                             static_cast<unsigned>(std::numeric_limits<std::uint16_t>::max()));
                return false;
            }
            for (std::size_t k = 0; k < order.size(); ++k) {
                const auto& row = rowsL[order[k]];
                ins.push_back(ctlBuf.pidToIdx.find(row.controlId)->second);
                outs.push_back(mapPidToIdx.find(row.animatedMapId)->second);
                froms.push_back(row.fromValue);
                tos.push_back(row.toValue);
                slopes.push_back(row.slope);
                cuts.push_back(row.cut);
            }
            numRowsPerLOD[static_cast<std::uint16_t>(L)] = static_cast<std::uint16_t>(accRows);
        }
        if (foreignControlRows != 0u) {
            char note[160];
            std::snprintf(note,
                          sizeof(note),
                          "animatedMaps: %u row(s) driven from a control the DNA does not hold; dropped",
                          foreignControlRows);
            addNote(report, Report::Code::AnimatedMapMappingsControlNotInDNA, note);
        }
        if (foreignMapRows != 0u) {
            char note[160];
            std::snprintf(note,
                          sizeof(note),
                          "animatedMaps: %u row(s) drive a map the DNA does not hold; dropped",
                          foreignMapRows);
            addNote(report, Report::Code::AnimatedMapMappingsMapNotInDNA, note);
        }
        writer.setAnimatedMapInputIndices(ins.data(), static_cast<std::uint16_t>(ins.size()));
        writer.setAnimatedMapOutputIndices(outs.data(), static_cast<std::uint16_t>(outs.size()));
        writer.setAnimatedMapFromValues(froms.data(), static_cast<std::uint16_t>(froms.size()));
        writer.setAnimatedMapToValues(tos.data(), static_cast<std::uint16_t>(tos.size()));
        writer.setAnimatedMapSlopeValues(slopes.data(), static_cast<std::uint16_t>(slopes.size()));
        writer.setAnimatedMapCutValues(cuts.data(), static_cast<std::uint16_t>(cuts.size()));
        const auto numStatedRowsPerLOD = fromFinestLOD(numRowsPerLOD, finestLOD);
        writer.setAnimatedMapLODs(numStatedRowsPerLOD.data(), static_cast<std::uint16_t>(numStatedRowsPerLOD.size()));
    }
    return true;
}

}  // namespace dna3tools
