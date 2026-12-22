// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
//
// dna3::Fragment -> legacy-DNA MachineLearnedBehavior export, and the import
// step that runs it for the names it derives (dnaMLControlNamesToDNA3).

#include "dna3tools/DNAConversion.h"
#include "dna3tools/Ids.h"
#include "dna3tools/Loss.h"
#include "dna3tools/ReportAccess.h"

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Views.h>
#include <dna3/types/Aliases.h>

#include <arrayview/ArrayView.h>

#include <n2io/Macros.h>

#include <tdm/CoordSys.h>
#include <tdm/Types.h>

#include <pma/TypeDefs.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <queue>
#include <utility>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3tools {

// The legacy name of an activation; false for Invalid and for any byte
// outside the enumeration, which the export refuses.
static bool legacyActivationOf(dna3::MLActivationFunctionType v, dna::ActivationFunction& legacy) {
    switch (v) {
    case dna3::MLActivationFunctionType::Linear:
        legacy = dna::ActivationFunction::linear;
        return true;
    case dna3::MLActivationFunctionType::ReLU:
        legacy = dna::ActivationFunction::relu;
        return true;
    case dna3::MLActivationFunctionType::LeakyReLU:
        legacy = dna::ActivationFunction::leakyrelu;
        return true;
    case dna3::MLActivationFunctionType::Tanh:
        legacy = dna::ActivationFunction::tanh;
        return true;
    case dna3::MLActivationFunctionType::Sigmoid:
        legacy = dna::ActivationFunction::sigmoid;
        return true;
    case dna3::MLActivationFunctionType::Invalid:
        return false;
    }
    return false;
}

dna::ActivationFunction activationFunctionFromDNA3(dna3::MLActivationFunctionType v) {
    auto legacy = dna::ActivationFunction::linear;
    if (!legacyActivationOf(v, legacy)) {
        assert(false && "mlLayerActivationGate admitted an activation without a legacy name");
    }
    return legacy;
}

dna::MachineLearnedBehaviorOperationType mlOperationTypeToExt(dna3::MLOperationType v) {
    switch (v) {
    case dna3::MLOperationType::Gather:
        return dna::MachineLearnedBehaviorOperationType::Gather;
    case dna3::MLOperationType::Network:
        return dna::MachineLearnedBehaviorOperationType::MLP;
    case dna3::MLOperationType::WeightedSum:
        return dna::MachineLearnedBehaviorOperationType::WeightedSum;
    case dna3::MLOperationType::ControlScatter:
    case dna3::MLOperationType::TransformScatter:
        return dna::MachineLearnedBehaviorOperationType::Scatter;
    case dna3::MLOperationType::Invalid:
    default:
        return dna::MachineLearnedBehaviorOperationType::Unspecified;
    }
}

const char* mlOperationTypeName(dna3::MLOperationType v) {
    switch (v) {
    case dna3::MLOperationType::Gather:
        return "Gather";
    case dna3::MLOperationType::Network:
        return "Network";
    case dna3::MLOperationType::WeightedSum:
        return "WeightedSum";
    case dna3::MLOperationType::ControlScatter:
        return "ControlScatter";
    case dna3::MLOperationType::TransformScatter:
        return "TransformScatter";
    case dna3::MLOperationType::Invalid:
    default:
        return "Invalid";
    }
}

namespace {

using impl::isNull;

// The legacy file lists only the dependencies naming an operation of the
// op's own graph; the entry for `op`, of `type`, leaving `numLeftOut` out. A
// sum's term leaves with its weight.
void noteDependenciesLeftOut(Report& report, dna3::MLOperationType type, n2io::PersistentId op, std::uint32_t numLeftOut) {
    char note[192];
    if (type == dna3::MLOperationType::WeightedSum) {
        std::snprintf(note,
                      sizeof(note),
                      "machineLearnedBehavior/WeightedSum operation %u: %u term(s) name no operation of its graph; "
                      "left out, with their weights where the sum holds them",
                      op.ordinal(),
                      numLeftOut);
        addNote(report, Report::Code::MLWeightedSumTermsLeftOut, note);
        return;
    }
    std::snprintf(note,
                  sizeof(note),
                  "machineLearnedBehavior/%s operation %u: %u dependenc(ies) name no operation of its graph; left out",
                  mlOperationTypeName(type),
                  op.ordinal(),
                  numLeftOut);
    addNote(report, Report::Code::MLOperationDependenciesLeftOut, note);
}

// A rotation sign as the legacy key value: negative is spelled 0.
std::uint16_t rotationSignToLegacy(tdm::rot_dir sign) {
    return sign == tdm::rot_dir::positive ? std::uint16_t{1} : std::uint16_t{0};
}

// Configuration rows by the op they name, (chunk, row); a second row
// naming an op the unit already configures is not the op's. The chunk that
// states no LOD is included: a never-active op lives there, at the owner LOD
// numLODs, and its configuration must still round-trip.
struct MLRowLoc {
    std::uint16_t chunk;
    std::uint32_t slot;
};
struct RowsByPid {
    impl::PidIndexMap indexOf;
    pma::Vector<MLRowLoc> rows;

    explicit RowsByPid(const pma::PolyAllocator<char>& alloc) :
        indexOf{impl::makeHashed<impl::PidIndexMap>(alloc)},
        rows{alloc} {
    }

    void insert(n2io::PersistentId op, std::uint16_t chunk, n2io::LengthType slot) {
        const std::uint32_t index = static_cast<std::uint32_t>(rows.size());
        if (indexOf.emplace(op, index).second) {
            rows.push_back(MLRowLoc{chunk, static_cast<std::uint32_t>(slot)});
        }
    }

    const MLRowLoc* find(n2io::PersistentId op) const {
        const auto it = indexOf.find(op);
        return it == indexOf.end() ? nullptr : &rows[it->second];
    }
};

// A Network op that has a configuration row, as part of legacy network
// `network`: `firstRow` is the first of its rows in that network's last
// layer, 0 for an op holding none of that layer or its first rows.
struct NetworkOp {
    n2io::PersistentId operation;
    std::uint32_t chunk;
    std::uint32_t slot;
    MLRowLoc row;
    std::uint32_t network;
    std::uint32_t firstRow;
};

// The legacy networks of a fragment. Every Network op with a configuration
// row heads one unless it is a PIECE of one. An op is stored as a piece
// where it has one layer and DNA's recorded listing lists it at no LOD
// while it sits in a listed chunk; stored so, it is one where it carries no
// mask, scatters alone name it, neither it nor its head is stored under the
// null id, and it holds rows of the last layer of its HEAD's network, the
// head being the nearest op assigned before it that is no piece - nearest,
// not next: an ordinal is never reassigned or reordered, so a removed op
// alone leaves a gap between the ops of one network, and the pieces behind
// a removed piece still continue it. Head and pieces are of one graph, each
// piece in a chunk whose union with the chunk of the op before it is that
// chunk (ChunkLODs::unionOf, the import's row rule), that op in a listed
// chunk, the pieces of one input width, activation and activation
// parameters. The head is the network's BODY where it is the one op the
// pieces name: it carries no mask, nothing but its pieces names it, its
// last layer is as wide as the pieces' input, and the legacy network is its
// layers followed by one layer of the pieces' rows in assignment order. Any
// other head holds the network's first rows: it has one layer shaped as the
// pieces', no mask and their dependency list, scatters alone name it, each
// piece sits in another chunk than the op before it, and the legacy
// network's one layer is the head's rows followed by the pieces'. An op stored as a piece that these
// conditions fail heads a network of its own, which the ops behind it
// continue under the same conditions: the rows left of a network whose head
// an edit removed. One ambiguity stands, and only once an edit removed a
// head: the rows left meet the conditions against the network assigned
// before theirs where that is a one-layer network of their graph,
// dependency list and shape ending in a listed chunk holding their chunk's
// LODs, and continue it - nothing stored tells them from its pieces, and
// their rows compute there what they did.
struct LegacyNetworks {
    using Layer = n2io::Proxy<const dna3::MLNetworkLayer>;
    using Layers = n2io::Buffer<Layer>;

    // `head` indexes `ops`, the `numPieces` ops behind it being its pieces;
    // `listed` is false for a head stored as a piece, whose recorded listing
    // is no listing of its network.
    struct Network {
        std::uint32_t head;
        std::uint32_t numPieces;
        bool body;
        bool listed;
    };

    const dna3::Fragment* fragment;
    pma::Vector<NetworkOp> ops;     // by id
    pma::Vector<Network> networks;  // by head id: the legacy network index
    impl::PidIndexMap opIndexOf;

    LegacyNetworks(const dna3::Fragment& stored, const pma::PolyAllocator<char>& alloc) :
        fragment{&stored},
        ops{alloc},
        networks{alloc},
        opIndexOf{impl::makeHashed<impl::PidIndexMap>(alloc)} {
    }

    Layers layersOf(const NetworkOp& op) const {
        return fragment->mlNetworks(op.row.chunk).networks()[op.row.slot].layers();
    }

    // The piece `operation` is; null for a head and for any other op.
    const NetworkOp* pieceOf(n2io::PersistentId operation) const {
        const auto it = opIndexOf.find(operation);
        return it == opIndexOf.end() || networks[ops[it->second].network].head == it->second ? nullptr : &ops[it->second];
    }

    // The network `operation` heads; `networks.size()` for a piece and for
    // any other op.
    std::size_t networkOf(n2io::PersistentId operation) const {
        const auto it = opIndexOf.find(operation);
        return it == opIndexOf.end() || networks[ops[it->second].network].head != it->second ? networks.size()
                                                                                             : ops[it->second].network;
    }

    // The op the legacy graph holds for `operation`: its network's head for
    // a piece, itself otherwise.
    n2io::PersistentId legacyOpOf(n2io::PersistentId operation) const {
        const NetworkOp* const piece = pieceOf(operation);
        return piece == nullptr ? operation : headOf(piece->network).operation;
    }

    const NetworkOp& headOf(std::size_t n) const {
        return ops[networks[n].head];
    }

    n2io::LengthType numLayers(std::size_t n) const {
        return layersOf(headOf(n)).length() + (networks[n].body ? 1u : 0u);
    }

    // The stored layers legacy layer `l` of network `n` is made of, in row
    // order: the head's own, the last layer's of a body none, then the
    // pieces' behind the last layer.
    std::size_t numParts(std::size_t n, n2io::LengthType l) const {
        return ownParts(n, l) + (l + 1u == numLayers(n) ? networks[n].numPieces : 0u);
    }

    Layer part(std::size_t n, n2io::LengthType l, std::size_t k) const {
        const std::size_t own = ownParts(n, l);
        return k < own ? layersOf(headOf(n))[l] : layersOf(ops[networks[n].head + 1u + (k - own)])[0u];
    }

    std::uint32_t width(std::size_t n, n2io::LengthType l) const {
        std::uint32_t rows = 0;
        for (std::size_t k = 0; k < numParts(n, l); ++k) {
            rows += part(n, l, k).numOutputs();
        }
        return rows;
    }

private:
    std::size_t ownParts(std::size_t n, n2io::LengthType l) const {
        return l < layersOf(headOf(n)).length() ? 1u : 0u;
    }
};

// The position of the first dependency of `list` at or after `from` that is
// no null; `list.length()` for none. A null dependency names no op, whatever
// a fragment stores under the null id.
template<class TList>
n2io::LengthType nextNonNull(const TList& list, n2io::LengthType from) {
    while (from < list.length() && isNull(list[from])) {
        ++from;
    }
    return from;
}

// The position of the one dependency of `list` that is no null;
// `list.length()` where none or several are.
template<class TList>
n2io::LengthType onlyNonNull(const TList& list) {
    const n2io::LengthType only = nextNonNull(list, 0u);
    return only < list.length() && nextNonNull(list, only + 1u) == list.length() ? only : list.length();
}

// `listings` are DNA's recorded LOD listings.
LegacyNetworks legacyNetworksOf(const dna3::Fragment& fragment,
                                std::uint16_t numLODs,
                                const pma::UnorderedMap<n2io::PersistentId, pma::Vector<n2io::UnitId>>& listings,
                                const pma::PolyAllocator<char>& alloc) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    LegacyNetworks out{fragment, alloc};
    const ChunkLODs chunks{fragment, dna3::units::mlOperationIdTable, alloc};
    // A chunk the import places an ML row in, below the exported LODs: where
    // DNA's listing of an op stored as a piece is the one its chunk gives.
    const auto listedChunk = [&chunks, numLODs](n2io::UnitId chunk) {
        return chunks.isChunkOfItsSet(chunk) && chunks.ownerOf(chunk) < numLODs;
    };
    RowsByPid networkRowByOp{alloc};
    for (std::uint32_t L = 0; L < listedUnitIdSpan(fragment, Format::DNA); ++L) {
        const auto networks = fragment.mlNetworks(L).networks();
        for (n2io::LengthType i = 0; i < networks.length(); ++i) {
            networkRowByOp.insert(networks[i].mlOperationId(), static_cast<std::uint16_t>(L), i);
        }
    }
    auto& ops = out.ops;
    for (std::uint32_t L = 0; L < listedUnitIdSpan(fragment, Format::DNA); ++L) {
        const auto view = fragment.mlOperations(L);
        const auto ids = view.ids();
        const auto types = view.types();
        for (std::uint32_t i = 0; i < ids.length() && i < types.length(); ++i) {
            if (types[i] != dna3::MLOperationType::Network) {
                continue;
            }
            const MLRowLoc* const row = networkRowByOp.find(ids[i]);
            if (row != nullptr) {
                ops.push_back(NetworkOp{ids[i], L, i, *row, 0u, 0u});
            }
        }
    }
    std::sort(ops.begin(), ops.end(), [](const NetworkOp& a, const NetworkOp& b) {
        return impl::pidBefore(a.operation, b.operation);
    });
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const std::uint32_t index = static_cast<std::uint32_t>(i);
        out.opIndexOf.emplace(ops[i].operation, index);
    }
    const auto masked = [&](const NetworkOp& op) {
        const auto regions = fragment.mlOperations(op.chunk).meshRegionIds();
        return op.slot < regions.length() && regions[op.slot].length() != 0u;
    };
    pma::Vector<std::uint8_t> storedAsPiece(ops.size(), std::uint8_t{0}, alloc);
    pma::Vector<std::uint8_t> piece(ops.size(), std::uint8_t{0}, alloc);
    bool any = false;
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const auto listed = listings.find(ops[i].operation);
        const bool listedAtNone = listed != listings.end() && listed->second.empty();
        storedAsPiece[i] = listedAtNone && listedChunk(ops[i].chunk) && out.layersOf(ops[i]).length() == 1u ? 1u : 0u;
        piece[i] = i != 0u && storedAsPiece[i] != 0u && !masked(ops[i]) ? 1u : 0u;
        any = any || piece[i] != 0u;
    }
    // The ops an op other than a scatter names: such a reader takes the op's
    // rows alone, which no legacy network of more rows gives it.
    auto namedByOther = impl::makeHashed<impl::PidIndexMap>(alloc);
    for (std::uint32_t L = 0; any && L < listedUnitIdSpan(fragment, Format::DNA); ++L) {
        const auto view = fragment.mlOperations(L);
        const auto types = view.types();
        const auto dependencies = view.dependencyOperationIds();
        for (std::uint32_t i = 0; i < types.length() && i < dependencies.length(); ++i) {
            if (types[i] == dna3::MLOperationType::ControlScatter || types[i] == dna3::MLOperationType::TransformScatter) {
                continue;
            }
            const auto list = dependencies[i];
            for (n2io::LengthType d = 0; d < list.length(); ++d) {
                const std::uint32_t unused = 0u;
                namedByOther.emplace(list[d], unused);
            }
        }
    }
    for (std::size_t i = 1u; i < ops.size(); ++i) {
        piece[i] = piece[i] != 0u && namedByOther.find(ops[i].operation) == namedByOther.end() ? 1u : 0u;
    }
    const auto graphOf = [&](const NetworkOp& op) {
        const auto graphs = fragment.mlOperations(op.chunk).mlGraphIds();
        return op.slot < graphs.length() ? n2io::PersistentId{graphs[op.slot]} : n2io::PersistentId{};
    };
    const auto dependenciesOf = [&](const NetworkOp& op) {
        const auto dependencies = fragment.mlOperations(op.chunk).dependencyOperationIds();
        return entryAt(dependencies, op.slot, n2io::Buffer<const n2io::PersistentId>{});
    };
    const auto shapedAlike = [](const LegacyNetworks::Layer& before, const LegacyNetworks::Layer& layer) -> bool {
        if (before.numInputs() != layer.numInputs() || before.activationFunction() != layer.activationFunction()) {
            return false;
        }
        const auto beforeParams = before.activationParams();
        const auto params = layer.activationParams();
        if (beforeParams.length() != params.length()) {
            return false;
        }
        for (n2io::LengthType k = 0; k < params.length(); ++k) {
            // Bits, not values: a NaN parameter is one parameter.
            const float a = beforeParams[k];
            const float b = params[k];
            if (std::memcmp(&a, &b, sizeof(float)) != 0) {
                return false;
            }
        }
        return true;
    };
    // Whether `op` holds rows of `network` behind `before`, its head or the
    // piece assigned before `op`; `body` is the form `op` reads the head in.
    const auto continues =
        [&](const LegacyNetworks::Network& network, const NetworkOp& before, const NetworkOp& op, bool& body) -> bool {
        const NetworkOp& head = ops[network.head];
        if (!listedChunk(before.chunk) || chunks.unionOf(op.chunk, before.chunk) != before.chunk ||
            !(graphOf(head) == graphOf(op)) || masked(head) || isNull(head.operation) || isNull(op.operation)) {
            return false;
        }
        const auto named = dependenciesOf(op);
        const n2io::LengthType only = onlyNonNull(named);
        body = only < named.length() && named[only] == head.operation;
        if (network.numPieces != 0u && body != network.body) {
            return false;
        }
        const auto headLayers = out.layersOf(head);
        const auto layer = out.layersOf(op)[0u];
        if (body) {
            return headLayers.length() != 0u && headLayers[headLayers.length() - 1u].numOutputs() == layer.numInputs() &&
                   (network.numPieces == 0u || shapedAlike(out.layersOf(before)[0u], layer));
        }
        const auto headNamed = dependenciesOf(head);
        if (op.chunk == before.chunk || headLayers.length() != 1u || namedByOther.find(head.operation) != namedByOther.end() ||
            headNamed.length() != named.length()) {
            return false;
        }
        for (n2io::LengthType d = 0; d < named.length(); ++d) {
            if (!(headNamed[d] == named[d])) {
                return false;
            }
        }
        return shapedAlike(out.layersOf(before)[0u], layer);
    };
    // A body an op that is none of its pieces names is no body, so its
    // first piece is none and the networks are derived again without it.
    for (bool settled = false; !settled;) {
        settled = true;
        out.networks.clear();
        for (std::size_t i = 0; i < ops.size(); ++i) {
            bool body = false;
            if (piece[i] != 0u && continues(out.networks.back(), ops[i - 1u], ops[i], body)) {
                auto& network = out.networks.back();
                const bool first = network.numPieces == 0u;
                network.body = body;
                ++network.numPieces;
                ops[i].network = static_cast<std::uint32_t>(out.networks.size() - 1u);
                ops[i].firstRow = first && body ? 0u : ops[i - 1u].firstRow + out.layersOf(ops[i - 1u])[0u].numOutputs();
                continue;
            }
            ops[i].network = static_cast<std::uint32_t>(out.networks.size());
            ops[i].firstRow = 0u;
            out.networks.push_back(LegacyNetworks::Network{static_cast<std::uint32_t>(i), 0u, false, storedAsPiece[i] == 0u});
        }
        for (std::uint32_t L = 0; any && L < listedUnitIdSpan(fragment, Format::DNA); ++L) {
            const auto view = fragment.mlOperations(L);
            const auto ids = view.ids();
            const auto dependencies = view.dependencyOperationIds();
            for (std::uint32_t i = 0; i < ids.length() && i < dependencies.length(); ++i) {
                const auto list = dependencies[i];
                for (n2io::LengthType d = 0; d < list.length(); ++d) {
                    const std::size_t n = out.networkOf(list[d]);
                    if (n == out.networks.size() || !out.networks[n].body) {
                        continue;
                    }
                    const NetworkOp* const reader = out.pieceOf(ids[i]);
                    if (reader != nullptr && reader->network == n) {
                        continue;
                    }
                    piece[out.networks[n].head + 1u] = 0u;
                    out.networks[n].body = false;
                    settled = false;
                }
            }
        }
    }
    return out;
    N2IO_IGNORE_USELESS_CAST_POP
}

// An op's dependency list as the legacy graph reads it.
struct DependencyRow {
    n2io::Buffer<const n2io::PersistentId> row;
    const LegacyNetworks* networks;

    n2io::LengthType length() const {
        return row.length();
    }

    n2io::PersistentId operator[](n2io::LengthType index) const {
        return networks->legacyOpOf(row[index]);
    }
};

// A Gather's inputs as the legacy file holds them: `indices` are the
// runtime-buffer positions of the inputs naming a legacy control, in list
// order, `leftOut` the list positions of the others, ascending. An input
// naming no legacy control - the null a removed control leaves, which
// evaluates as 0.0, or a control the DNA does not list - has no runtime
// position, so the file holds no row for it, under a Loss entry, and every
// reader of the gather's rows is written without that row, the rows behind
// it staying with their inputs.
struct GatherInputs {
    pma::Vector<std::uint16_t> indices;
    pma::Vector<std::uint32_t> leftOut;
};

// A scatter entry's positions in the legacy output vector of the op it
// reads: the stored ones count from the first row of the piece the scatter
// names and over the rows `leftOut` lists, null where the file holds every
// row. An entry naming a row of `leftOut` is left out of the file with its
// output: its position is 0xFFFFFFFF, inside no span, and one past it is 0;
// a position at or past 0xFFFFFFFF reads 0xFFFFFFFE, beyond every span.
struct SourceRow {
    n2io::Buffer<const std::uint32_t> row;
    std::uint32_t base;
    const pma::Vector<std::uint32_t>* leftOut;

    n2io::LengthType length() const {
        return row.length();
    }

    n2io::LengthType leftOutEntries() const {
        n2io::LengthType entries = 0u;
        for (n2io::LengthType i = 0; leftOut != nullptr && i < row.length(); ++i) {
            entries += (*this)[i] == 0xFFFFFFFFu ? 1u : 0u;
        }
        return entries;
    }

    std::uint32_t operator[](n2io::LengthType index) const {
        std::uint32_t position = row[index];
        if (leftOut != nullptr) {
            const auto behind = std::lower_bound(leftOut->begin(), leftOut->end(), position);
            if (behind != leftOut->end() && *behind == position) {
                return 0xFFFFFFFFu;
            }
            position -= static_cast<std::uint32_t>(behind - leftOut->begin());
        }
        return position >= 0xFFFFFFFFu - base ? 0xFFFFFFFEu : position + base;
    }
};

// Whether `a` and `b`, ascending row lists, null for none, hold the same
// rows below `span`.
bool sameRowsBelow(const pma::Vector<std::uint32_t>* a, const pma::Vector<std::uint32_t>* b, std::uint32_t span) {
    const auto below = [span](const pma::Vector<std::uint32_t>* rows) {
        return rows == nullptr ? std::ptrdiff_t{0} : std::lower_bound(rows->begin(), rows->end(), span) - rows->begin();
    };
    const std::ptrdiff_t length = below(a);
    return a == b || (length == below(b) && (length == 0 || std::equal(a->begin(), a->begin() + length, b->begin())));
}

// The rows of one dependency a first layer reads: `width` stored, the ones
// `leftOut` lists not in the file, null where it holds every row.
struct DependencyRows {
    std::uint32_t width;
    const pma::Vector<std::uint32_t>* leftOut;
};

// `part`'s weights onto `out` without the columns of the rows `reads` leaves
// out; `reads` lists a layer's dependencies in order, its weights one row of
// their widths per bias, or is empty where the file holds every column.
void appendWeights(const LegacyNetworks::Layer& part, const pma::Vector<DependencyRows>& reads, pma::Vector<float>& out) {
    const auto weights = part.weights();
    const n2io::LengthType length = weights.length();
    if (reads.empty()) {
        for (n2io::LengthType w = 0; w < length; ++w) {
            out.push_back(weights[w]);
        }
        return;
    }
    n2io::LengthType w = 0;
    while (w < length) {
        const n2io::LengthType rowStart = w;
        for (const DependencyRows& read : reads) {
            std::size_t next = 0u;
            for (std::uint32_t k = 0; k < read.width && w < length; ++k, ++w) {
                if (read.leftOut != nullptr && next < read.leftOut->size() && (*read.leftOut)[next] == k) {
                    ++next;
                    continue;
                }
                out.push_back(weights[w]);
            }
        }
        if (w == rowStart) {
            return;
        }
    }
}

}  // namespace

// The stand-in name the export derives for a fused ML control from the
// joint attribute its scatter output writes: `CTRL_ML_<joint>.<attribute>`.
static impl::String mlStandInName(const char* jointName, dna3::JointAttribute attribute, const pma::PolyAllocator<char>& alloc) {
    auto name = impl::makeString("CTRL_ML_", std::strlen("CTRL_ML_"), alloc);
    name += jointName;
    name += ".";
    name += legacyAttributeTag(attribute);
    return name;
}

// The module's legacy rotation type is its outputs' rotation family across
// every TransformScatter op: Quaternion when any rotation output is a
// quaternion component, Euler otherwise - a module without rotation outputs
// is Euler, the import having refused a Quaternion-typed one. False when
// both families occur - legacy DNA has one rotation type per module.
static bool mlJointsRotationFamily(const dna3::Fragment& fragment, bool& quaternion) {
    quaternion = false;
    bool euler = false;
    for (std::uint32_t L = 0; L < listedUnitIdSpan(fragment, Format::DNA); ++L) {
        const auto rows = fragment.mlTransformScatters(L).transformScatters();
        for (n2io::LengthType s = 0; s < rows.length(); ++s) {
            const auto attrBuf = rows[s].outputAttributes();
            for (std::uint32_t i = 0; i < attrBuf.length(); ++i) {
                quaternion = quaternion || inFamily(attrBuf[i], dna3::JointAttribute::QuaternionX, 4u);
                euler = euler || inFamily(attrBuf[i], dna3::JointAttribute::EulerX, 3u);
            }
        }
    }
    return !(quaternion && euler);
}

// Checks, before any writer call, whether every network layer's activation
// has a legacy name: Invalid (an activation the import did not know) or a
// byte outside the enumeration refuses rather than export as linear.
static bool mlLayerActivationGate(const dna3::Fragment& fragment) {
    for (std::uint32_t L = 0; L < listedUnitIdSpan(fragment, Format::DNA); ++L) {
        const auto networks = fragment.mlNetworks(L).networks();
        for (n2io::LengthType n = 0; n < networks.length(); ++n) {
            const auto layers = networks[n].layers();
            for (n2io::LengthType l = 0; l < layers.length(); ++l) {
                auto legacy = dna::ActivationFunction::linear;
                if (!legacyActivationOf(layers[l].activationFunction(), legacy)) {
                    std::fprintf(stderr,
                                 "exportDNAStream: the network of ML operation %u layer %u carries an activation "
                                 "legacy DNA has no name for; the export refuses\n",
                                 networks[n].mlOperationId().ordinal(),
                                 static_cast<unsigned>(l));
                    return false;
                }
            }
        }
    }
    return true;
}

// The legacy slot of a joint output attribute in a module of the given
// rotation family: translation 3 slots, the family's rotation slots
// (quaternion 4, Euler 3), then scale; false for an attribute outside that
// layout.
static bool mlJointsSlotOf(dna3::JointAttribute attr, bool quaternionModule, std::uint16_t& slot) {
    const auto rotationX = quaternionModule ? dna3::JointAttribute::QuaternionX : dna3::JointAttribute::EulerX;
    const std::uint32_t rotationSpan = quaternionModule ? 4u : 3u;
    if (inFamily(attr, dna3::JointAttribute::TranslationX, 3u)) {
        slot = static_cast<std::uint16_t>(componentOf(attr, dna3::JointAttribute::TranslationX, 3u));
        return true;
    }
    if (inFamily(attr, rotationX, rotationSpan)) {
        slot = static_cast<std::uint16_t>(3u + componentOf(attr, rotationX, rotationSpan));
        return true;
    }
    if (inFamily(attr, dna3::JointAttribute::ScaleX, 3u)) {
        slot = static_cast<std::uint16_t>(3u + rotationSpan + componentOf(attr, dna3::JointAttribute::ScaleX, 3u));
        return true;
    }
    return false;
}

// Checks, before any writer call, whether the TransformScatter outputs have
// a legacy layout - one rotation family, and every attribute in translation
// (3 slots), that family (quaternion 4, Euler 3) or scale. Mixed families
// or a tag outside the families refuse: legacy DNA cannot express the
// module. Every row is checked, null joint or not.
static bool mlJointsAttributeGate(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    bool isQuat = false;
    if (!mlJointsRotationFamily(fragment, isQuat)) {
        std::fprintf(stderr,
                     "exportDNAStream: TransformScatter outputs mix Euler and quaternion rotation components; "
                     "legacy DNA has one rotation type per module\n");
        return false;
    }
    for (std::uint32_t L = 0; L < listedUnitIdSpan(fragment, Format::DNA); ++L) {
        const auto rows = fragment.mlTransformScatters(L).transformScatters();
        for (n2io::LengthType s = 0; s < rows.length(); ++s) {
            const auto attrBuf = rows[s].outputAttributes();
            const auto outBuf = rows[s].outputJointIds();
            for (std::uint32_t i = 0; i < attrBuf.length(); ++i) {
                const auto attr = attrBuf[i];
                std::uint16_t slot = 0;
                if (mlJointsSlotOf(attr, isQuat, slot)) {
                    continue;
                }
                const auto jointNames = legacyJointNames(fragment, alloc);
                const auto nameAt = i < outBuf.length() ? jointNames.find(outBuf[i]) : jointNames.end();
                std::fprintf(stderr,
                             "exportDNAStream: TransformScatter output for joint \"%s\" carries attribute 0x%02X, "
                             "which the module's %s rotation layout has no slot for; legacy DNA cannot express it\n",
                             nameAt != jointNames.end() ? nameAt->second.c_str() : "",
                             static_cast<unsigned>(attr),
                             isQuat ? "quaternion" : "Euler");
                return false;
            }
        }
    }
    return true;
}

// Checks, before any writer call, that every TransformScatter op carries
// the same convention - legacy DNA has one rig-wide value - and, for each
// row family it writes that has a measure (translationMeasure for a
// translation row, rotationMeasure for a Euler row), the descriptor's:
// legacy DNA has no key for a measure of the module and the legacy
// evaluator reads its Euler outputs in the file's rotation unit and adds
// its translation outputs, unscaled, to deltas of the file's translation
// unit, so an op naming another measure for such rows, or none, has no
// legacy form. A measure no row of the op is a number of does not refuse:
// the ops naming one other than the descriptor's are one Loss entry on
// `report`, behind every refusal of the gate. `out` receives the convention:
// without an op, the rig's own (the legacy evaluator's reading of a module
// without one).
static bool mlTransformScatterConventionGate(const dna3::Fragment& fragment,
                                             tdm::coord_sys& outCoords,
                                             tdm::rot_seq& outSequence,
                                             tdm::rot_sign& outSigns,
                                             Report& report) {
    bool seen = false;
    n2io::PersistentId first{};
    unsigned dropped = 0u;
    unsigned firstDropped = 0u;
    const char* firstDroppedMeasure = nullptr;
    outCoords = fragment.descriptor().coordinateSystem();
    outSequence = fragment.descriptor().rotationSequence();
    outSigns = fragment.descriptor().rotationSigns();
    for (std::uint32_t L = 0; L < listedUnitIdSpan(fragment, Format::DNA); ++L) {
        const auto rows = fragment.mlTransformScatters(L).transformScatters();
        for (n2io::LengthType s = 0; s < rows.length(); ++s) {
            const tdm::coord_sys cs = rows[s].coordinateSystem();
            const tdm::rot_seq seq = rows[s].rotationSequence();
            const tdm::rot_sign rs = rows[s].rotationSigns();
            const auto attributes = rows[s].outputAttributes();
            bool translationRow = false;
            bool eulerRow = false;
            for (n2io::LengthType i = 0; i < attributes.length(); ++i) {
                translationRow = translationRow || inFamily(attributes[i], dna3::JointAttribute::TranslationX, 3u);
                eulerRow = eulerRow || inFamily(attributes[i], dna3::JointAttribute::EulerX, 3u);
            }
            const char* measure = nullptr;
            const char* family = nullptr;
            bool named = false;
            if (translationRow && rows[s].translationMeasure() != fragment.descriptor().translationMeasure()) {
                measure = "translationMeasure";
                family = "translation";
                named = rows[s].translationMeasure() != dna3::TranslationMeasure::Invalid;
            } else if (eulerRow && rows[s].rotationMeasure() != fragment.descriptor().rotationMeasure()) {
                measure = "rotationMeasure";
                family = "Euler";
                named = rows[s].rotationMeasure() != dna3::RotationMeasure::Invalid;
            }
            if (measure != nullptr) {
                std::fprintf(stderr,
                             named ? "exportDNAStream: TransformScatter op %u carries a %s other than the descriptor's for its "
                                     "%s rows; legacy DNA reads them in the file's unit, so the export refuses\n"
                                   : "exportDNAStream: TransformScatter op %u names no %s for its %s rows; legacy DNA reads "
                                     "them in the file's unit, so the export refuses\n",
                             rows[s].mlOperationId().ordinal(),
                             measure,
                             family);
                return false;
            }
            const bool translationDropped = !translationRow &&
                                            rows[s].translationMeasure() != dna3::TranslationMeasure::Invalid &&
                                            rows[s].translationMeasure() != fragment.descriptor().translationMeasure();
            const bool rotationDropped = !eulerRow && rows[s].rotationMeasure() != dna3::RotationMeasure::Invalid &&
                                         rows[s].rotationMeasure() != fragment.descriptor().rotationMeasure();
            if (translationDropped || rotationDropped) {
                if (dropped == 0u) {
                    firstDropped = rows[s].mlOperationId().ordinal();
                    firstDroppedMeasure = translationDropped ? "translationMeasure" : "rotationMeasure";
                }
                ++dropped;
            }
            if (!seen) {
                seen = true;
                first = rows[s].mlOperationId();
                outCoords = cs;
                outSequence = seq;
                outSigns = rs;
                continue;
            }
            const bool same = cs.x == outCoords.x && cs.y == outCoords.y && cs.z == outCoords.z && seq == outSequence &&
                              rs.x == outSigns.x && rs.y == outSigns.y && rs.z == outSigns.z;
            if (!same) {
                std::fprintf(stderr,
                             "exportDNAStream: TransformScatter ops %u and %u carry different conventions "
                             "(coordinate system, rotation sequence or rotation signs); legacy DNA has one rig-wide value, "
                             "so the export refuses\n",
                             first.ordinal(),
                             rows[s].mlOperationId().ordinal());
                return false;
            }
        }
    }
    if (dropped != 0u) {
        char note[320];
        std::snprintf(note,
                      sizeof(note),
                      "machineLearnedBehavior/TransformScatter ops: %u name a measure no row of theirs is a number of, "
                      "other than the descriptor's, op %u the first (its %s); legacy DNA has no key for it: dropped, and "
                      "an import of the export writes the file's unit",
                      dropped,
                      firstDropped,
                      firstDroppedMeasure);
        addNote(report, Report::Code::MLScatterUnreadMeasureOtherThanDescriptor, note);
    }
    return true;
}

// The body of dna3MLBehaviorToDNA. `slotNamesOnly` non-null - the one
// form with null writers: the writers and `numMeshes` are unread and the
// pass ends once it holds the name the export gives each slot of DNA's ML
// control space; `report` and `written` take what it states up to there,
// and a refusal prints as the export's.
static bool mlBehaviorToDNA(const dna3::Fragment& fragment,
                            dna::MachineLearnedBehaviorWriter* legacyWriter,
                            dna::MachineLearnedBehaviorExtWriter* extWriter,
                            std::uint16_t numLODs,
                            std::uint16_t finestLOD,
                            std::uint16_t numMeshes,
                            Report& report,
                            DNALayersWritten& written,
                            pma::Vector<impl::String>* slotNamesOnly,
                            const pma::PolyAllocator<char>& alloc) {
    assert((slotNamesOnly != nullptr || (legacyWriter != nullptr && extWriter != nullptr)) &&
           "the export writes through both of its writers");
    N2IO_IGNORE_USELESS_CAST_PUSH
    const std::uint32_t numChunks = listedUnitIdSpan(fragment, Format::DNA);
    // The legacy ML control space: the recorded DNA enumeration (a null
    // slot was fused into a TransformScatter output), else the ordinal
    // order. Fused outputs the record does not cover take fresh slots at the
    // end.
    const auto mlOrder = mlControlOrderOf(fragment, Format::DNA, alloc);
    // Emptiness gate must look at the ML data itself, not just ML controls:
    // an ML layer can legally target only raw/psd/rbf controls (numNets > 0
    // or an ext op graph with no ML controls at all), and keying on the
    // control count alone would silently drop it from the export.
    bool anyMLData = !mlOrder.empty();
    for (std::uint32_t L = 0; !anyMLData && L < numChunks; ++L) {
        anyMLData = fragment.mlNetworks(L).networks().length() != 0u || fragment.mlOperations(L).ids().length() != 0u ||
                    fragment.mlTransformScatters(L).transformScatters().length() != 0u;
    }
    if (!anyMLData) {
        return true;
    }
    written.machineLearnedBehavior = true;
    tdm::coord_sys conventionCoords{};
    tdm::rot_seq conventionSequence{};
    tdm::rot_sign conventionSigns{};
    if (!mlJointsAttributeGate(fragment, alloc) || !mlLayerActivationGate(fragment) ||
        !mlTransformScatterConventionGate(fragment, conventionCoords, conventionSequence, conventionSigns, report)) {
        return false;
    }

    // Runtime control buffer layout (RigLogic convention): [raw | psd | ml | rbf],
    // the raw and PSD ranges as long as the DNA lists the export
    // states those controls from.
    const auto rawOrder = rawControlOrderOf(fragment, Format::DNA, alloc);
    const auto psdOrder = psdControlOrderOf(fragment, Format::DNA, alloc);
    const std::uint16_t numRawControlsRev = static_cast<std::uint16_t>(rawOrder.size());
    const std::uint16_t mlRangeStartRev = static_cast<std::uint16_t>(rawOrder.size() + psdOrder.size());

    // PID -> DNA control index maps, one per control namespace.
    const auto rawCtrlPidToGlobal = pidToFormatIdx(rawOrder, alloc);
    const auto psdPidToGlobal = pidToFormatIdx(psdOrder, alloc);

    RowsByPid gatherRowByOp{alloc};
    RowsByPid scatterRowByOp{alloc};
    RowsByPid transformRowByOp{alloc};
    RowsByPid wsumRowByOp{alloc};
    for (std::uint32_t L = 0; L < numChunks; ++L) {
        const auto gathers = fragment.mlGathers(static_cast<std::uint32_t>(L)).gathers();
        for (n2io::LengthType i = 0; i < gathers.length(); ++i) {
            gatherRowByOp.insert(gathers[i].mlOperationId(), static_cast<std::uint16_t>(L), i);
        }
        const auto controlScatters = fragment.mlControlScatters(static_cast<std::uint32_t>(L)).controlScatters();
        for (n2io::LengthType i = 0; i < controlScatters.length(); ++i) {
            scatterRowByOp.insert(controlScatters[i].mlOperationId(), static_cast<std::uint16_t>(L), i);
        }
        const auto transformScatters = fragment.mlTransformScatters(static_cast<std::uint32_t>(L)).transformScatters();
        for (n2io::LengthType i = 0; i < transformScatters.length(); ++i) {
            transformRowByOp.insert(transformScatters[i].mlOperationId(), static_cast<std::uint16_t>(L), i);
        }
        const auto weightedSums = fragment.mlWeightedSums(static_cast<std::uint32_t>(L)).weightedSums();
        for (n2io::LengthType i = 0; i < weightedSums.length(); ++i) {
            wsumRowByOp.insert(weightedSums[i].mlOperationId(), static_cast<std::uint16_t>(L), i);
        }
    }

    // Network namespace: the legacy networks are numbered by their heads'
    // rank by id (the import authors the mirror's Network ops in net
    // order). The Gather and ControlScatter ops rank by id the same
    // way for the mirror's per-net chains.
    const auto dnaLODSets = readFormatLODSets(fragment, Format::DNA, alloc);
    const auto legacyNetworks = legacyNetworksOf(fragment, numLODs, dnaLODSets, alloc);
    if (legacyNetworks.networks.size() > 0xFFFFu) {
        std::fprintf(stderr,
                     "exportDNAStream: %zu neural networks, past the 65535 legacy DNA counts in 16 bits; the "
                     "export refuses\n",
                     legacyNetworks.networks.size());
        return false;
    }
    const std::uint16_t numNets = static_cast<std::uint16_t>(legacyNetworks.networks.size());
    auto gatherOpsById = impl::makeVec<n2io::PersistentId>(alloc);
    auto controlScatterOpsById = impl::makeVec<n2io::PersistentId>(alloc);
    for (std::uint32_t L = 0; L < numChunks; ++L) {
        const auto view = fragment.mlOperations(static_cast<std::uint32_t>(L));
        const auto ids = view.ids();
        const auto types = view.types();
        for (std::uint32_t i = 0; i < ids.length() && i < types.length(); ++i) {
            if (types[i] == dna3::MLOperationType::Gather) {
                gatherOpsById.push_back(ids[i]);
            } else if (types[i] == dna3::MLOperationType::ControlScatter) {
                controlScatterOpsById.push_back(ids[i]);
            }
        }
    }
    std::sort(gatherOpsById.begin(), gatherOpsById.end(), impl::pidBefore);
    std::sort(controlScatterOpsById.begin(), controlScatterOpsById.end(), impl::pidBefore);
    // ML-control-PID -> legacy slot.
    const auto mlCtrlPidToGlobal = pidToFormatIdx(mlOrder, alloc);
    // RBF controls occupy the tail of the runtime buffer; net I/O may
    // legally reference them (the forward accepts the whole
    // [raw|psd|ml|rbf] range).
    const auto rbfCtrlPidToGlobal = pidToFormatIdx(rbfControlOrderOf(fragment, Format::DNA, alloc), alloc);

    // Graph and op identity rows live at their owner LODs' chunks. Graphs have no
    // owner: the chunk union sorted by id gives graph rank ==
    // mlTypeIndex; an op belongs to the graph its mlGraphIds cell names (null
    // or unknown = detached, skipped).
    //
    // The evaluation order is DERIVED, never stored: topological over the
    // graph's dependencyOperationIds, ties by table order (chunk ascending,
    // then slot) - at every step the first ready op in table order; a
    // dependency outside the graph never blocks. DNA-ext sets are derived
    // from it: level(op) = 0 for an op with no in-graph dependency, else 1 +
    // the max level of its dependencies. A cycle has no valid layering:
    // every op it leaves unready (its members and everything downstream)
    // follows the ready ops in table order and takes ONE level after the
    // last ready level (level 0 when nothing is ready), so no ready op's
    // consumer precedes it and the remainder's edges are emitted as they
    // are. One set per (level, type) present, sets
    // ordered by level then by type Gather, Network, WeightedSum, Scatter
    // (Invalid last); an op's ext index is its position within the set in
    // ASSIGNMENT order - ordinals record the authored ext order, while the
    // evaluation order's tie-break is a runtime concern that never reaches
    // the ext layout, so a set whose ops sit at different owner LODs keeps
    // its authored numbering - except the scatters over one network, which
    // stand in the order of their positions. The per-LOD index lists, op
    // emission and dependency inverse map all read these positions.
    struct MLRowRef {
        n2io::PersistentId pid;
        std::uint16_t chunk;
        std::uint32_t slot;
    };
    const auto byId = [](const MLRowRef& a, const MLRowRef& b) { return impl::pidBefore(a.pid, b.pid); };
    auto graphPidsByT = impl::makeVec<n2io::PersistentId>(alloc);
    auto graphTByPid = impl::makeHashed<impl::PidIndexMap>(alloc);
    {
        const auto ids = fragment.mlGraphs().ids();
        for (std::uint32_t i = 0; i < ids.length(); ++i)
            graphPidsByT.push_back(ids[i]);
    }
    if (graphPidsByT.size() > 0xFFFFu) {
        std::fprintf(stderr,
                     "exportDNAStream: %zu ML graphs, past the 65535 Ext ML types legacy DNA indexes in 16 "
                     "bits; the export refuses\n",
                     graphPidsByT.size());
        return false;
    }
    std::sort(graphPidsByT.begin(), graphPidsByT.end(), impl::pidBefore);
    for (std::size_t r = 0; r < graphPidsByT.size(); ++r) {
        const std::uint32_t index = static_cast<std::uint32_t>(r);
        graphTByPid.emplace(graphPidsByT[r], index);
    }

    // Derived-set types by rank; both scatter kinds are the legacy Scatter.
    const dna3::MLOperationType kTypeByRank[] = {dna3::MLOperationType::Gather,
                                                 dna3::MLOperationType::Network,
                                                 dna3::MLOperationType::WeightedSum,
                                                 dna3::MLOperationType::ControlScatter,
                                                 dna3::MLOperationType::Invalid};
    const std::size_t kTypeRanks = sizeof(kTypeByRank) / sizeof(kTypeByRank[0]);
    struct MLOpRec {
        std::uint16_t chunk;
        std::uint32_t slot;
        n2io::PersistentId pid;
        dna3::MLOperationType type;
        pma::Vector<n2io::UnitId> activeLods;

        explicit MLOpRec(const pma::PolyAllocator<char>& alloc) :
            chunk{0},
            slot{0},
            pid{},
            type{dna3::MLOperationType::Invalid},
            activeLods{alloc} {
        }
    };
    struct MLOpTSO {
        std::uint16_t T;
        std::uint16_t S;
        std::uint16_t O;
    };
    auto depRowOf = [&](const MLOpRec& rec) -> DependencyRow {
        const auto depsCol = fragment.mlOperations(static_cast<std::uint32_t>(rec.chunk)).dependencyOperationIds();
        return DependencyRow{(rec.slot < depsCol.length()) ? depsCol[rec.slot] : n2io::Buffer<const n2io::PersistentId>{},
                             &legacyNetworks};
    };
    auto isScatterKind = [](dna3::MLOperationType t) {
        return t == dna3::MLOperationType::ControlScatter || t == dna3::MLOperationType::TransformScatter;
    };
    // Every op of every graph, in table order (chunk ascending, then slot);
    // a piece is no legacy op. `sourceBaseOf` is the SourceRow base of a
    // scatter op naming a piece.
    auto sourceBaseOf = impl::makeHashed<impl::PidIndexMap>(alloc);
    auto graphOps = impl::makeVec<pma::Vector<MLOpRec>>(alloc);
    graphOps.resize(graphPidsByT.size());
    for (std::uint32_t L = 0; L < numChunks; ++L) {
        const auto view = fragment.mlOperations(static_cast<std::uint32_t>(L));
        const auto ids = view.ids();
        const auto mlGraphIds = view.mlGraphIds();
        const auto types = view.types();
        for (std::uint32_t i = 0; i < ids.length() && i < mlGraphIds.length(); ++i) {
            const auto gIt = graphTByPid.find(mlGraphIds[i]);
            if (gIt == graphTByPid.end() || legacyNetworks.pieceOf(ids[i]) != nullptr)
                continue;
            MLOpRec rec{alloc};
            rec.chunk = static_cast<std::uint16_t>(L);
            rec.slot = i;
            rec.pid = ids[i];
            rec.type = (i < types.length()) ? types[i] : dna3::MLOperationType::Invalid;
            if (legacyNetworks.ops.size() != legacyNetworks.networks.size() && isScatterKind(rec.type)) {
                const auto dependencies = view.dependencyOperationIds();
                const auto list = entryAt(dependencies, i, n2io::Buffer<const n2io::PersistentId>{});
                for (n2io::LengthType d = 0; d < list.length(); ++d) {
                    const NetworkOp* const piece = legacyNetworks.pieceOf(list[d]);
                    if (piece != nullptr) {
                        sourceBaseOf.emplace(ids[i], piece->firstRow);
                        break;
                    }
                }
            }
            // The op runs where its placement says, under DNA's own listing
            // where one is recorded for it; the lists index numLODs-sized
            // tables below, so a listed LOD beyond the exported ones is
            // dropped here, once, and recorded.
            const auto listed = dnaLODSets.find(ids[i]);
            const std::size_t headed = legacyNetworks.networkOf(ids[i]);
            const bool unlistedHead = headed != legacyNetworks.networks.size() && !legacyNetworks.networks[headed].listed;
            rec.activeLods = listed != dnaLODSets.end() && !unlistedHead
                                 ? listed->second
                                 : activityOf(fragment, dna3::units::mlOperationIdTable, L, numLODs, alloc);
            if (unlistedHead) {
                char placed[64];
                impl::listingText(rec.activeLods, placed);
                char note[320];
                std::snprintf(note,
                              sizeof(note),
                              "machineLearnedBehavior/Network operation %u: stored as rows behind a network's head and "
                              "continues no network, so no listing of its network is recorded; the export lists the network "
                              "at LODs [%s], where the operation is stored",
                              static_cast<unsigned>(ids[i].ordinal()),
                              placed);
                addNote(report, Report::Code::MLNetworkListingUnrecorded, note);
            }
            for (std::size_t k = 0; k < rec.activeLods.size();) {
                if (rec.activeLods[k] < numLODs) {
                    ++k;
                    continue;
                }
                char note[160];
                std::snprintf(note,
                              sizeof(note),
                              "ml operation ordinal %u: active at LOD %u, beyond the %u LOD(s) exported; dropped",
                              static_cast<unsigned>(ids[i].ordinal()),
                              static_cast<unsigned>(rec.activeLods[k]),
                              static_cast<unsigned>(numLODs));
                addNote(report, Report::Code::ActivationBeyondExportedLODs, note);
                rec.activeLods.erase(rec.activeLods.begin() + static_cast<std::ptrdiff_t>(k));
            }
            graphOps[gIt->second].push_back(rec);
        }
    }
    // `recs` holds the first op of each id; `recTSOs`, parallel to it, each
    // op's graph from here, and its set and position once the sets are
    // derived.
    auto recs = impl::makeVec<const MLOpRec*>(alloc);
    auto recTSOs = impl::makeVec<MLOpTSO>(alloc);
    auto recIndexOf = impl::makeHashed<impl::PidIndexMap>(alloc);
    for (std::size_t T = 0; T < graphOps.size(); ++T) {
        for (const auto& rec : graphOps[T]) {
            const std::uint32_t index = static_cast<std::uint32_t>(recs.size());
            if (recIndexOf.emplace(rec.pid, index).second) {
                recs.push_back(&rec);
                recTSOs.push_back(MLOpTSO{static_cast<std::uint16_t>(T), 0u, 0u});
            }
        }
    }
    auto recOf = [&](n2io::PersistentId pid) -> const MLOpRec* {
        const auto it = recIndexOf.find(pid);
        return it == recIndexOf.end() ? nullptr : recs[it->second];
    };
    // The position in `recs` of the op a dependency `pid` of an op of graph
    // `T` names; kNotListed for an id naming no op or an op of another
    // graph, which the file lists no dependency for.
    const std::uint32_t kNotListed = 0xFFFFFFFFu;
    auto listedDependencyOf = [&](std::size_t T, n2io::PersistentId pid) -> std::uint32_t {
        const auto it = isNull(pid) ? recIndexOf.end() : recIndexOf.find(pid);
        return it != recIndexOf.end() && recTSOs[it->second].T == T ? it->second : kNotListed;
    };
    // Legacy DNA states an Ext ML type through its operations, so a graph
    // without any after the last graph with some has no type the writer
    // states; the one graph of a netless legacy rig is the mirror's, which
    // the import authors again.
    {
        std::size_t stated = 0u;
        for (std::size_t T = 0; T < graphOps.size(); ++T) {
            stated = graphOps[T].empty() ? stated : T + 1u;
        }
        if (graphOps.size() > 1u && stated < graphOps.size()) {
            char note[224];
            std::snprintf(note,
                          sizeof(note),
                          "mlGraphs: %zu graph(s) without operations after the last graph with any; legacy DNA states an ML "
                          "type through its operations; dropped",
                          graphOps.size() - stated);
            addNote(report, Report::Code::MLGraphsWithoutOperations, note);
        }
    }

    // PID -> runtime-buffer uint16 index (inverse of the forward resolution).
    // The RBF range starts behind the recorded ML slots: an export that
    // appends slots to them refuses where the rig carries RBF controls.
    const std::uint16_t rbfRangeStartRev = static_cast<std::uint16_t>(mlRangeStartRev + mlOrder.size());
    auto rtIdxFromPid = [&](n2io::PersistentId pid) -> std::uint16_t {
        auto rIt = rawCtrlPidToGlobal.find(pid);
        if (rIt != rawCtrlPidToGlobal.end())
            return rIt->second;
        auto pIt = psdPidToGlobal.find(pid);
        if (pIt != psdPidToGlobal.end()) {
            return static_cast<std::uint16_t>(numRawControlsRev + pIt->second);
        }
        auto mIt = mlCtrlPidToGlobal.find(pid);
        if (mIt != mlCtrlPidToGlobal.end()) {
            return static_cast<std::uint16_t>(mlRangeStartRev + mIt->second);
        }
        auto bIt = rbfCtrlPidToGlobal.find(pid);
        if (bIt != rbfCtrlPidToGlobal.end()) {
            return static_cast<std::uint16_t>(rbfRangeStartRev + bIt->second);
        }
        return static_cast<std::uint16_t>(0xFFFFu);
    };
    const std::uint32_t kNoRow = 0xFFFFFFFFu;
    // `gatherInputsAt` is parallel to `recs`: the entry of `gatherInputs` of
    // an op that is a Gather holding a configuration entry, kNoInputs for
    // any other - an MLGather entry naming an op of another kind configures
    // nothing.
    const std::uint32_t kNoInputs = 0xFFFFFFFFu;
    auto gatherInputs = impl::makeVec<GatherInputs>(alloc);
    gatherInputs.reserve(gatherRowByOp.rows.size());
    pma::Vector<std::uint32_t> gatherInputsAt(recs.size(), kNoInputs, alloc);
    bool anyInputLeftOut = false;
    for (std::size_t r = 0; r < recs.size(); ++r) {
        const MLRowLoc* const at = recs[r]->type == dna3::MLOperationType::Gather ? gatherRowByOp.find(recs[r]->pid) : nullptr;
        if (at == nullptr) {
            continue;
        }
        const auto row = fragment.mlGathers(at->chunk).gathers()[at->slot].inputControlIds();
        GatherInputs inputs{impl::makeVec<std::uint16_t>(alloc), impl::makeVec<std::uint32_t>(alloc)};
        N2IO_IGNORE_USELESS_CAST_PUSH
        inputs.indices.reserve(static_cast<std::size_t>(row.length()));
        N2IO_IGNORE_USELESS_CAST_POP
        for (std::uint32_t k = 0; k < row.length(); ++k) {
            const auto rt = rtIdxFromPid(row[k]);
            if (rt == static_cast<std::uint16_t>(0xFFFFu)) {
                inputs.leftOut.push_back(k);
            } else {
                inputs.indices.push_back(rt);
            }
        }
        anyInputLeftOut = anyInputLeftOut || !inputs.leftOut.empty();
        gatherInputsAt[r] = static_cast<std::uint32_t>(gatherInputs.size());
        gatherInputs.push_back(std::move(inputs));
    }
    // An op without an entry of `gatherInputs` has no inputs.
    const GatherInputs noGatherInputs{impl::makeVec<std::uint16_t>(alloc), impl::makeVec<std::uint32_t>(alloc)};
    auto gatherInputsOf = [&](n2io::PersistentId op) -> const GatherInputs& {
        const auto it = recIndexOf.find(op);
        const std::uint32_t at = it == recIndexOf.end() ? kNoInputs : gatherInputsAt[it->second];
        return at == kNoInputs ? noGatherInputs : gatherInputs[at];
    };
    // The position in `recs` of the first dependency of an op of graph `T`
    // the file lists naming an op of `type`, of any type for Invalid;
    // kNotListed for none.
    auto firstListedDependencyOf = [&](const MLOpRec& rec, std::size_t T, dna3::MLOperationType type) -> std::uint32_t {
        const auto deps = depRowOf(rec);
        for (std::uint32_t d = 0; d < deps.length(); ++d) {
            const std::uint32_t at = listedDependencyOf(T, deps[d]);
            if (at != kNotListed && (type == dna3::MLOperationType::Invalid || recs[at]->type == type)) {
                return at;
            }
        }
        return kNotListed;
    };
    // The op whose rows an op's output is, as a consumer reads it: a Gather
    // or a Network itself, for a WeightedSum that of its first dependency the
    // file lists; null for an op outside the graphs or of another kind, a
    // WeightedSum listing no dependency, or a chain longer than the op count
    // (a cycle). A dependency of another graph is no dependency the file
    // lists; the walk skips it, so it never changes graph.
    // `producerAt`, parallel to `recs`, keeps the walk's answer for the op it
    // was asked of: an op named many times is walked once.
    const std::uint32_t kNoProducer = 0xFFFFFFFFu;
    const std::uint32_t kUnwalked = 0xFFFFFFFEu;
    pma::Vector<std::uint32_t> producerAt(recs.size(), kUnwalked, alloc);
    auto producerOf = [&](n2io::PersistentId op) -> const MLOpRec* {
        const auto asked = recIndexOf.find(op);
        if (asked == recIndexOf.end()) {
            return nullptr;
        }
        std::uint32_t& known = producerAt[asked->second];
        std::uint32_t at = asked->second;
        for (std::size_t hops = 0; known == kUnwalked && hops <= recs.size(); ++hops) {
            const auto type = at == kNotListed ? dna3::MLOperationType::Invalid : recs[at]->type;
            if (type == dna3::MLOperationType::WeightedSum) {
                at = firstListedDependencyOf(*recs[at], recTSOs[at].T, dna3::MLOperationType::Invalid);
            } else {
                known = type == dna3::MLOperationType::Gather || type == dna3::MLOperationType::Network ? at : kNoProducer;
            }
        }
        known = known == kUnwalked ? kNoProducer : known;
        return known == kNoProducer ? nullptr : recs[known];
    };
    // The width an op produces: its producer's inputs or last layer
    // numOutputs; false without a producer, for a Gather or a Network
    // without a configuration entry and for a layerless network.
    auto producedWidthOf = [&](n2io::PersistentId op, std::uint32_t& width) -> bool {
        const MLOpRec* const producer = producerOf(op);
        if (producer == nullptr) {
            return false;
        }
        if (producer->type == dna3::MLOperationType::Gather) {
            const std::uint32_t at = gatherInputsAt[recIndexOf.find(producer->pid)->second];
            if (at == kNoInputs) {
                return false;
            }
            width = static_cast<std::uint32_t>(gatherInputs[at].indices.size() + gatherInputs[at].leftOut.size());
            return true;
        }
        const std::size_t n = legacyNetworks.networkOf(producer->pid);
        if (n == numNets || legacyNetworks.numLayers(n) == 0u) {
            return false;
        }
        width = legacyNetworks.width(n, legacyNetworks.numLayers(n) - 1u);
        return true;
    };
    // The rows of an op's output the file does not hold, ascending: its
    // producer's left-out inputs; null where the file holds every row.
    auto leftOutRowsOf = [&](n2io::PersistentId op) -> const pma::Vector<std::uint32_t>* {
        const MLOpRec* const producer = anyInputLeftOut ? producerOf(op) : nullptr;
        if (producer == nullptr) {
            return nullptr;
        }
        const GatherInputs& inputs = gatherInputsOf(producer->pid);
        return inputs.leftOut.empty() ? nullptr : &inputs.leftOut;
    };
    // The rows left out of the vector a scatter's positions count in: the
    // output of its first Network dependency the file lists, which holds
    // every row - no entry of a scatter a Network feeds is left out - else
    // of the first dependency the file lists.
    auto scatterLeftOutRowsOf = [&](n2io::PersistentId op) -> const pma::Vector<std::uint32_t>* {
        const auto at = anyInputLeftOut ? recIndexOf.find(op) : recIndexOf.end();
        if (at == recIndexOf.end() ||
            firstListedDependencyOf(*recs[at->second], recTSOs[at->second].T, dna3::MLOperationType::Network) != kNotListed) {
            return nullptr;
        }
        const std::uint32_t first =
            firstListedDependencyOf(*recs[at->second], recTSOs[at->second].T, dna3::MLOperationType::Invalid);
        return first == kNotListed ? nullptr : leftOutRowsOf(recs[first]->pid);
    };
    // A WeightedSum sums its dependencies row by row, so its output lacks a
    // row only where every dependency it reads does: false, with the refusal
    // on stderr, for one a dependency of which leaves other rows below its
    // width out than its first - a dependency with every row it reads left
    // out among them, though the sum without it and its weight would read
    // the same. A sum without a width reads no row; a dependency the file
    // does not list is no term of the sum.
    auto weightedSumRowsGate = [&](const MLOpRec& sum, std::size_t T) -> bool {
        std::uint32_t width = 0u;
        producedWidthOf(sum.pid, width);
        const auto* const rows = leftOutRowsOf(sum.pid);
        const auto deps = depRowOf(sum);
        for (std::uint32_t d = 0; d < deps.length(); ++d) {
            std::uint32_t read = 0u;
            if (listedDependencyOf(T, deps[d]) == kNotListed || !producedWidthOf(deps[d], read) ||
                sameRowsBelow(rows, leftOutRowsOf(deps[d]), width)) {
                continue;
            }
            std::fprintf(stderr,
                         "exportDNAStream: WeightedSum op %u reads op %u, out of which inputs naming no legacy "
                         "control leave other rows than out of its first dependency; legacy DNA holds no row for such an "
                         "input and sums the dependencies row by row, so the export refuses\n",
                         static_cast<unsigned>(sum.pid.ordinal()),
                         static_cast<unsigned>(deps[d].ordinal()));
            return false;
        }
        return true;
    };
    // The dependencies of network `n`'s first layer, whose inputs are their
    // rows in list order, into `out` where a row is left out. A dependency
    // the file does not list or whose width the export cannot derive - a
    // null one among them, whose span the stored layer keeps - is counted
    // without a row, so such a layer holds more weights per bias than rows
    // are counted and refuses. False, with the refusal on stderr, where a
    // row is left out and a part of the layer does not hold one weight per
    // bias for every row counted: its weights tell no column of an input.
    auto firstLayerColumnsGate = [&](std::size_t n, pma::Vector<DependencyRows>& out) -> bool {
        const auto at = recIndexOf.find(legacyNetworks.headOf(n).operation);
        if (at == recIndexOf.end() || legacyNetworks.numLayers(n) == 0u) {
            return true;
        }
        const MLOpRec* const head = recs[at->second];
        const std::size_t T = recTSOs[at->second].T;
        const auto deps = depRowOf(*head);
        bool any = false;
        n2io::LengthType read = 0u;
        for (std::uint32_t d = 0; d < deps.length(); ++d) {
            std::uint32_t width = 0u;
            if (listedDependencyOf(T, deps[d]) != kNotListed && producedWidthOf(deps[d], width)) {
                any = any || leftOutRowsOf(deps[d]) != nullptr;
                read += width;
            }
        }
        if (!any) {
            return true;
        }
        for (std::size_t k = 0; k < legacyNetworks.numParts(n, 0u); ++k) {
            const auto part = legacyNetworks.part(n, 0u, k);
            const n2io::LengthType weights = part.weights().length();
            const n2io::LengthType biases = part.biases().length();
            if (biases == 0u ? weights == 0u : weights % biases == 0u && weights / biases == read) {
                continue;
            }
            std::fprintf(
                stderr,
                "exportDNAStream: the network of ML operation %u reads %llu rows, an input naming no "
                "legacy control among them, where a part of its first layer holds %llu weights for %llu biases; legacy DNA "
                "holds no row for such an input and the weights do not tell its column, so the export refuses\n",
                static_cast<unsigned>(head->pid.ordinal()),
                static_cast<unsigned long long>(read),
                static_cast<unsigned long long>(weights),
                static_cast<unsigned long long>(biases));
            return false;
        }
        for (std::uint32_t d = 0; d < deps.length(); ++d) {
            std::uint32_t width = 0u;
            if (listedDependencyOf(T, deps[d]) != kNotListed && producedWidthOf(deps[d], width)) {
                out.push_back(DependencyRows{width, leftOutRowsOf(deps[d])});
            }
        }
        return true;
    };
    // Parallel to the legacy networks where an input is left out.
    auto firstLayerLeftOut = impl::makeVec<pma::Vector<DependencyRows>>(alloc);
    const pma::Vector<DependencyRows> noLeftOutColumns(alloc);
    if (anyInputLeftOut) {
        for (std::size_t r = 0; r < recs.size(); ++r) {
            if (recs[r]->type == dna3::MLOperationType::WeightedSum && !weightedSumRowsGate(*recs[r], recTSOs[r].T)) {
                return false;
            }
        }
        firstLayerLeftOut.resize(numNets, noLeftOutColumns);
        for (std::size_t n = 0; n < numNets; ++n) {
            if (!firstLayerColumnsGate(n, firstLayerLeftOut[n])) {
                return false;
            }
        }
    }

    // An op's configuration lists; empty for an op without a row.
    auto controlScatterRow = [&](n2io::PersistentId op) -> n2io::Buffer<const n2io::PersistentId> {
        const auto* at = scatterRowByOp.find(op);
        if (at == nullptr) {
            return n2io::Buffer<const n2io::PersistentId>{};
        }
        return fragment.mlControlScatters(at->chunk).controlScatters()[at->slot].outputMLControlIds();
    };
    auto transformJointRow = [&](n2io::PersistentId op) -> n2io::Buffer<const n2io::PersistentId> {
        const auto* at = transformRowByOp.find(op);
        if (at == nullptr) {
            return n2io::Buffer<const n2io::PersistentId>{};
        }
        return fragment.mlTransformScatters(at->chunk).transformScatters()[at->slot].outputJointIds();
    };
    auto transformAttrRow = [&](n2io::PersistentId op) -> n2io::Buffer<const dna3::JointAttribute> {
        const auto* at = transformRowByOp.find(op);
        if (at == nullptr) {
            return n2io::Buffer<const dna3::JointAttribute>{};
        }
        return fragment.mlTransformScatters(at->chunk).transformScatters()[at->slot].outputAttributes();
    };
    // A scatter entry's work-buffer positions, parallel to its output row.
    auto sourceRowOf = [&](n2io::PersistentId op, n2io::Buffer<const std::uint32_t> row) -> SourceRow {
        const auto baseIt = sourceBaseOf.find(op);
        return SourceRow{row, baseIt == sourceBaseOf.end() ? 0u : baseIt->second, scatterLeftOutRowsOf(op)};
    };
    auto controlScatterSourceRow = [&](n2io::PersistentId op) -> SourceRow {
        const auto* at = scatterRowByOp.find(op);
        if (at == nullptr) {
            return SourceRow{n2io::Buffer<const std::uint32_t>{}, 0u, nullptr};
        }
        return sourceRowOf(op, fragment.mlControlScatters(at->chunk).controlScatters()[at->slot].sourceIndices());
    };
    auto transformSourceRow = [&](n2io::PersistentId op) -> SourceRow {
        const auto* at = transformRowByOp.find(op);
        if (at == nullptr) {
            return SourceRow{n2io::Buffer<const std::uint32_t>{}, 0u, nullptr};
        }
        return sourceRowOf(op, fragment.mlTransformScatters(at->chunk).transformScatters()[at->slot].sourceIndices());
    };
    auto memberSourceRow = [&](const MLOpRec& member) -> SourceRow {
        return member.type == dna3::MLOperationType::ControlScatter ? controlScatterSourceRow(member.pid)
                                                                    : transformSourceRow(member.pid);
    };
    // A member's row length, its outputs': the row gate refuses a positions
    // or attributes column of any other length, so every read behind it
    // stays within this one length.
    auto memberRowLength = [&](const MLOpRec& member) -> n2io::LengthType {
        return member.type == dna3::MLOperationType::ControlScatter ? controlScatterRow(member.pid).length()
                                                                    : transformJointRow(member.pid).length();
    };
    // The positions a scatter op's rows read: `first` the lowest, `span`
    // one past the highest; kNoRow and 0 without a row.
    struct Extent {
        std::uint32_t first;
        std::uint32_t span;
    };
    auto extentOf = [&](const MLOpRec& member) -> Extent {
        Extent extent{kNoRow, 0u};
        const auto sources = memberSourceRow(member);
        const auto rows = memberRowLength(member);
        for (n2io::LengthType i = 0; i < rows; ++i) {
            extent.first = std::min(extent.first, sources[i]);
            extent.span = std::max(extent.span, sources[i] + 1u);
        }
        return extent;
    };

    // What a scatter entry writes: a control, or a joint's attribute.
    struct ScatterOutput {
        n2io::PersistentId object;
        dna3::JointAttribute attribute;

        bool operator<(const ScatterOutput& other) const {
            if (!(object == other.object)) {
                return impl::pidBefore(object, other.object);
            }
            return attribute < other.attribute;
        }
    };
    auto scatterOutputAt = [&](const MLOpRec& rec, n2io::LengthType i) -> ScatterOutput {
        if (rec.type == dna3::MLOperationType::ControlScatter) {
            return ScatterOutput{controlScatterRow(rec.pid)[i], dna3::JointAttribute::Invalid};
        }
        return ScatterOutput{transformJointRow(rec.pid)[i], entryAt(transformAttrRow(rec.pid), i, dna3::JointAttribute::Invalid)};
    };
    auto leftOutOutputs = impl::makeVec<ScatterOutput>(alloc);
    // Legacy scatter positions index the uint16 runtime buffer, one per
    // output row: a positions or attributes column not parallel to its
    // outputs or a position at or beyond 0xFFFF has no legacy shape and
    // refuses before any scatter is grouped (dna3algo::validate judges the
    // same rows, and the export's gate refuses them first). A TransformScatter
    // op's id also holds the ControlScatter row its output list is read from
    // where the op represents no group: that row is judged the same.
    auto positionsGate = [&](n2io::PersistentId op, const SourceRow& sources, n2io::LengthType rows) -> bool {
        if (sources.length() != rows) {
            std::fprintf(stderr,
                         "exportDNAStream: scatter op %u carries %u positions for %u outputs; the export refuses\n",
                         op.ordinal(),
                         static_cast<unsigned>(sources.length()),
                         static_cast<unsigned>(rows));
            return false;
        }
        for (n2io::LengthType i = 0; i < rows; ++i) {
            if (sources[i] != kNoRow && sources[i] >= kMLOutputPositionSpan) {
                std::fprintf(stderr,
                             "exportDNAStream: scatter op %u reads position %u, beyond the legacy runtime buffer; "
                             "the export refuses\n",
                             op.ordinal(),
                             static_cast<unsigned>(sources.row[i]));
                return false;
            }
        }
        return true;
    };
    for (std::size_t T = 0; T < graphOps.size(); ++T) {
        for (const auto& rec : graphOps[T]) {
            if (!isScatterKind(rec.type)) {
                continue;
            }
            const auto sources = memberSourceRow(rec);
            const auto rows = memberRowLength(rec);
            if (!positionsGate(rec.pid, sources, rows)) {
                return false;
            }
            if (rec.type == dna3::MLOperationType::TransformScatter &&
                !positionsGate(rec.pid, controlScatterSourceRow(rec.pid), controlScatterRow(rec.pid).length())) {
                return false;
            }
            if (rec.type == dna3::MLOperationType::TransformScatter && transformAttrRow(rec.pid).length() != rows) {
                std::fprintf(stderr,
                             "exportDNAStream: scatter op %u carries %u attributes for %u outputs; the export "
                             "refuses\n",
                             rec.pid.ordinal(),
                             static_cast<unsigned>(transformAttrRow(rec.pid).length()),
                             static_cast<unsigned>(rows));
                return false;
            }
            for (n2io::LengthType i = 0; i < rows; ++i) {
                if (sources[i] != kNoRow) {
                    continue;
                }
                // A null output writes nothing a listed entry could write too.
                const ScatterOutput output = scatterOutputAt(rec, i);
                if (!(output.object == n2io::PersistentId{})) {
                    leftOutOutputs.push_back(output);
                }
            }
        }
    }

    // Scatter groups: the scatter-kind ops of one graph naming the same
    // ops as the legacy graph reads them, whatever their kind, are ONE
    // legacy scatter over one work buffer (TransformScatter ops hold its
    // paired outputs by position, ControlScatter twins the controls) where
    // their positions follow on from one another - a gap, where another
    // scatter's parameters sit in the network's output vector, closes a group
    // and opens the next, and a member without a row joins the first. A lone
    // ControlScatter op is that legacy scatter as it stands and forms no
    // group. The first TransformScatter op in id order, else the first op,
    // represents the group in the derived sets; the other members are folded
    // into it. `groupActive` is the union of the members' activity.
    struct ScatterGroup {
        pma::Vector<const MLOpRec*> members;  // in id order
        pma::Vector<n2io::UnitId> groupActive;

        explicit ScatterGroup(const pma::PolyAllocator<char>& alloc) :
            members{alloc},
            groupActive{alloc} {
        }
    };
    const std::uint32_t kNoGroup = 0xFFFFFFFFu;
    auto groups = impl::makeVec<ScatterGroup>(alloc);
    auto groupRep = impl::makeVec<n2io::PersistentId>(alloc);  // parallel to `groups`
    auto groupOfMember = impl::makeHashed<impl::PidIndexMap>(alloc);
    auto groupRepsBySet = impl::makeVec<n2io::PersistentId>(alloc);
    for (std::size_t T = 0; T < graphOps.size(); ++T) {
        struct Candidate {
            pma::Vector<n2io::PersistentId> deps;
            const MLOpRec* rec;
        };
        auto candidates = impl::makeVec<Candidate>(alloc);
        // An op whose id an earlier op holds joins no group: the groups are
        // keyed by id.
        for (const auto& rec : graphOps[T]) {
            if (!isScatterKind(rec.type) || recOf(rec.pid) != &rec) {
                continue;
            }
            Candidate c{pma::Vector<n2io::PersistentId>{alloc}, &rec};
            const auto depRow = depRowOf(rec);
            for (std::uint32_t d = 0; d < depRow.length(); ++d) {
                if (!isNull(depRow[d])) {
                    c.deps.push_back(depRow[d]);
                }
            }
            std::sort(c.deps.begin(), c.deps.end(), impl::pidBefore);
            candidates.push_back(std::move(c));
        }
        std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
            if (a.deps.size() != b.deps.size()) {
                return a.deps.size() < b.deps.size();
            }
            for (std::size_t k = 0; k < a.deps.size(); ++k) {
                if (!(a.deps[k] == b.deps[k])) {
                    return impl::pidBefore(a.deps[k], b.deps[k]);
                }
            }
            return impl::pidBefore(a.rec->pid, b.rec->pid);
        });
        auto makeGroup = [&](const pma::Vector<const MLOpRec*>& members) {
            const MLOpRec* rep = nullptr;
            for (const auto* member : members) {
                if (rep == nullptr || (member->type == rep->type ? impl::pidBefore(member->pid, rep->pid)
                                                                 : member->type == dna3::MLOperationType::TransformScatter)) {
                    rep = member;
                }
            }
            if (rep == nullptr || (members.size() == 1u && rep->type == dna3::MLOperationType::ControlScatter)) {
                return;
            }
            ScatterGroup group{alloc};
            pma::Vector<std::uint8_t> active(numLODs, std::uint8_t{0}, alloc);
            for (const auto* member : members) {
                group.members.push_back(member);
                const std::uint32_t index = static_cast<std::uint32_t>(groups.size());
                groupOfMember.emplace(member->pid, index);
                for (const auto L : member->activeLods) {
                    if (L < numLODs) {
                        active[L] = 1u;
                    }
                }
            }
            std::sort(group.members.begin(), group.members.end(), [](const MLOpRec* a, const MLOpRec* b) {
                return impl::pidBefore(a->pid, b->pid);
            });
            for (std::uint16_t L = 0; L < numLODs; ++L) {
                if (active[L] != 0u) {
                    group.groupActive.push_back(L);
                }
            }
            groupRepsBySet.push_back(rep->pid);
            groupRep.push_back(rep->pid);
            groups.push_back(std::move(group));
        };
        struct Placed {
            Extent extent;
            const MLOpRec* rec;
        };
        std::size_t begin = 0;
        while (begin < candidates.size()) {
            std::size_t end = begin + 1u;
            while (end < candidates.size() && candidates[end].deps == candidates[begin].deps) {
                ++end;
            }
            auto placed = impl::makeVec<Placed>(alloc);
            for (std::size_t k = begin; k < end; ++k) {
                placed.push_back(Placed{extentOf(*candidates[k].rec), candidates[k].rec});
            }
            std::sort(placed.begin(), placed.end(), [&](const Placed& a, const Placed& b) {
                const bool aNone = a.extent.first == kNoRow;
                const bool bNone = b.extent.first == kNoRow;
                if (aNone != bNone) {
                    return aNone;
                }
                if (a.extent.first != b.extent.first) {
                    return a.extent.first < b.extent.first;
                }
                return impl::pidBefore(a.rec->pid, b.rec->pid);
            });
            auto members = impl::makeVec<const MLOpRec*>(alloc);
            bool spanned = false;
            std::uint32_t groupSpan = 0;
            // The positions the group's ControlScatter members read. The twins
            // one legacy scatter splits into read disjoint positions, so a twin
            // reading one of them belongs to another legacy scatter (scatters
            // over no network all read their positions from 0).
            pma::Vector<std::uint8_t> twinRead(alloc);
            auto readsATwinPosition = [&](const MLOpRec& rec) -> bool {
                if (rec.type != dna3::MLOperationType::ControlScatter) {
                    return false;
                }
                const auto sources = controlScatterSourceRow(rec.pid);
                const auto rows = controlScatterRow(rec.pid).length();
                for (n2io::LengthType i = 0; i < rows; ++i) {
                    if (sources[i] < twinRead.size() && twinRead[sources[i]] != 0u) {
                        return true;
                    }
                }
                return false;
            };
            auto markTwinPositions = [&](const MLOpRec& rec) {
                if (rec.type != dna3::MLOperationType::ControlScatter) {
                    return;
                }
                const auto sources = controlScatterSourceRow(rec.pid);
                const auto rows = controlScatterRow(rec.pid).length();
                for (n2io::LengthType i = 0; i < rows; ++i) {
                    if (sources[i] == kNoRow) {
                        continue;
                    }
                    if (sources[i] >= twinRead.size()) {
                        twinRead.resize(static_cast<std::size_t>(sources[i]) + 1u, std::uint8_t{0});
                    }
                    twinRead[sources[i]] = 1u;
                }
            };
            for (const auto& member : placed) {
                if (member.extent.first == kNoRow) {
                    members.push_back(member.rec);
                    continue;
                }
                if (spanned && (member.extent.first > groupSpan || readsATwinPosition(*member.rec))) {
                    makeGroup(members);
                    members.clear();
                    twinRead.clear();
                    groupSpan = 0u;
                }
                markTwinPositions(*member.rec);
                members.push_back(member.rec);
                spanned = true;
                groupSpan = std::max(groupSpan, member.extent.span);
            }
            if (!members.empty()) {
                makeGroup(members);
            }
            begin = end;
        }
    }
    // Keyed by id: an op stored under a folded member's id, a hostile
    // fragment's, is folded too and leaves the derivation.
    auto isFolded = [&](const MLOpRec& rec) -> bool {
        const auto it = groupOfMember.find(rec.pid);
        return it != groupOfMember.end() && !(groupRep[it->second] == rec.pid);
    };
    auto representativeOf = [&](n2io::PersistentId pid) -> n2io::PersistentId {
        const auto it = groupOfMember.find(pid);
        return it == groupOfMember.end() ? pid : groupRep[it->second];
    };
    // The group a representative stands for; kNoGroup for any other PID.
    auto groupOfRep = [&](n2io::PersistentId pid) -> std::uint32_t {
        const auto it = groupOfMember.find(pid);
        return it != groupOfMember.end() && groupRep[it->second] == pid ? it->second : kNoGroup;
    };
    // The lowest position a scatter op the derived sets emit reads: its
    // group's members' for a representative, its own otherwise; kNoRow
    // without a row.
    auto firstPositionOf = [&](const MLOpRec& rec) -> std::uint32_t {
        const auto g = groupOfRep(rec.pid);
        if (g == kNoGroup) {
            return extentOf(rec).first;
        }
        std::uint32_t first = kNoRow;
        for (const auto* member : groups[g].members) {
            first = std::min(first, extentOf(*member).first);
        }
        return first;
    };

    auto setRankByT = impl::makeVec<pma::Vector<std::uint32_t>>(alloc);  // kTypeByRank index per derived set
    setRankByT.resize(graphPidsByT.size());
    auto opsByTS = impl::makeVec<pma::Vector<pma::Vector<MLOpRec>>>(alloc);
    opsByTS.resize(graphPidsByT.size());
    {
        auto rankOf = [&](dna3::MLOperationType t) -> std::size_t {
            if (t == dna3::MLOperationType::TransformScatter) {
                t = dna3::MLOperationType::ControlScatter;
            }
            for (std::size_t r = 0; r + 1u < kTypeRanks; ++r)
                if (kTypeByRank[r] == t)
                    return r;
            return kTypeRanks - 1u;
        };
        for (std::size_t T = 0; T < graphPidsByT.size(); ++T) {
            // Folded group members leave the derivation; an edge into one
            // lands on its representative.
            auto ops = impl::makeVec<const MLOpRec*>(alloc);
            for (const auto& rec : graphOps[T]) {
                if (!isFolded(rec)) {
                    ops.push_back(&rec);
                }
            }
            // Op indices are table rows and fit 32 bits.
            const std::uint32_t n = static_cast<std::uint32_t>(ops.size());
            auto indexOf = impl::makeHashed<impl::PidIndexMap>(alloc);
            for (std::uint32_t i = 0; i < n; ++i)
                indexOf.emplace(ops[i]->pid, i);
            // In-graph edges resolved once per op (ops are indexed in table
            // order, so index order is the tie-break).
            auto deps = impl::makeVec<pma::Vector<std::uint32_t>>(alloc);
            deps.resize(n);
            auto dependents = impl::makeVec<pma::Vector<std::uint32_t>>(alloc);
            dependents.resize(n);
            pma::Vector<std::uint32_t> pending(n, std::uint32_t{0}, alloc);
            for (std::uint32_t i = 0; i < n; ++i) {
                const auto depRow = depRowOf(*ops[i]);
                for (std::uint32_t d = 0; d < depRow.length(); ++d) {
                    const auto jIt = isNull(depRow[d]) ? indexOf.end() : indexOf.find(representativeOf(depRow[d]));
                    if (jIt == indexOf.end())
                        continue;
                    deps[i].push_back(jIt->second);
                    dependents[jIt->second].push_back(i);
                    ++pending[i];
                }
            }
            std::priority_queue<std::uint32_t, pma::Vector<std::uint32_t>, std::greater<std::uint32_t>> readyOps{
                std::greater<std::uint32_t>{},
                pma::Vector<std::uint32_t>{alloc}};
            for (std::uint32_t i = 0; i < n; ++i) {
                if (pending[i] == 0u)
                    readyOps.push(i);
            }
            pma::Vector<std::uint8_t> emitted(n, std::uint8_t{0}, alloc);
            auto order = impl::makeVec<std::uint32_t>(alloc);
            order.reserve(n);
            while (!readyOps.empty()) {
                const std::uint32_t i = readyOps.top();
                readyOps.pop();
                emitted[i] = 1u;
                order.push_back(i);
                for (std::size_t k = 0; k < dependents[i].size(); ++k) {
                    if (--pending[dependents[i][k]] == 0u)
                        readyOps.push(dependents[i][k]);
                }
            }
            const std::size_t numReady = order.size();
            for (std::uint32_t i = 0; i < n; ++i) {
                if (!emitted[i])
                    order.push_back(i);
            }
            // The scatter-kind ops over one Network op (their first network
            // dependency the file lists) are one chain: the legacy evaluator
            // concatenates their parameters in (set, op) order, so the export
            // keeps them in the order of their positions - every member at
            // the deepest member's level, position order within a set.
            auto chainOf = impl::makeVec<pma::Vector<std::uint32_t>>(alloc);
            chainOf.resize(n);
            pma::Vector<std::uint32_t> chainIndexOf(n, kNoGroup, alloc);
            for (std::uint32_t i = 0; i < n; ++i) {
                const std::uint32_t net = isScatterKind(ops[i]->type)
                                              ? firstListedDependencyOf(*ops[i], T, dna3::MLOperationType::Network)
                                              : kNotListed;
                const auto netIt = net == kNotListed ? indexOf.end() : indexOf.find(recs[net]->pid);
                if (netIt == indexOf.end()) {
                    continue;
                }
                chainOf[netIt->second].push_back(i);
                chainIndexOf[i] = netIt->second;
            }
            pma::Vector<std::uint32_t> keys(n, std::uint32_t{0}, alloc);  // level * kTypeRanks + rank
            pma::Vector<std::uint32_t> levels(n, std::uint32_t{0}, alloc);
            pma::Vector<std::uint32_t> floors(n, std::uint32_t{0}, alloc);
            std::uint32_t maxLevel = 0;
            // Raising a chain raises its members' dependents. At the least
            // fixed point every level is below n, so a chain reaching n feeds
            // itself - one member another, or two chains each other - and is
            // left as it stands, as is a chain it lifts there; the offset
            // gates check them.
            for (std::size_t pass = 0; pass <= n; ++pass) {
                maxLevel = 0;
                for (std::size_t k = 0; k < numReady; ++k) {
                    const std::uint32_t i = order[k];
                    std::uint32_t level = floors[i];
                    for (std::size_t d = 0; d < deps[i].size(); ++d)
                        level = std::max(level, levels[deps[i][d]] + 1u);
                    levels[i] = level;
                    maxLevel = std::max(maxLevel, level);
                }
                bool raised = false;
                for (std::uint32_t net = 0; net < n; ++net) {
                    std::uint32_t deepest = 0;
                    for (const auto i : chainOf[net]) {
                        deepest = std::max(deepest, levels[i]);
                    }
                    if (deepest >= n) {
                        continue;
                    }
                    for (const auto i : chainOf[net]) {
                        if (floors[i] < deepest) {
                            floors[i] = deepest;
                            raised = true;
                        }
                    }
                }
                if (!raised) {
                    break;
                }
            }
            for (std::size_t k = 0; k < numReady; ++k) {
                const std::uint32_t i = order[k];
                keys[i] = static_cast<std::uint32_t>(levels[i] * kTypeRanks + rankOf(ops[i]->type));
            }
            if (numReady < n) {
                const std::uint32_t remainderLevel = numReady == 0u ? 0u : maxLevel + 1u;
                maxLevel = remainderLevel;
                for (std::size_t k = numReady; k < n; ++k) {
                    levels[order[k]] = remainderLevel;
                    keys[order[k]] = static_cast<std::uint32_t>(remainderLevel * kTypeRanks + rankOf(ops[order[k]]->type));
                }
            }
            const std::size_t keySpan = (maxLevel + 1u) * kTypeRanks;
            pma::Vector<std::uint8_t> present(keySpan, std::uint8_t{0}, alloc);
            for (std::uint32_t i = 0; i < n; ++i)
                present[keys[i]] = 1u;
            pma::Vector<std::uint16_t> setOfKey(keySpan, std::uint16_t{0}, alloc);
            for (std::size_t key = 0; key < keySpan; ++key) {
                if (!present[key])
                    continue;
                setOfKey[key] = static_cast<std::uint16_t>(setRankByT[T].size());
                setRankByT[T].push_back(static_cast<std::uint32_t>(key % kTypeRanks));
            }
            opsByTS[T].resize(setRankByT[T].size());
            auto opsInIdOrder = impl::makeVec<std::uint32_t>(alloc);
            opsInIdOrder.reserve(n);
            for (std::uint32_t i = 0; i < n; ++i)
                opsInIdOrder.push_back(i);
            std::sort(opsInIdOrder.begin(), opsInIdOrder.end(), [&](std::uint32_t a, std::uint32_t b) {
                return impl::pidBefore(ops[a]->pid, ops[b]->pid);
            });
            auto indicesByTS = impl::makeVec<pma::Vector<std::uint32_t>>(alloc);
            indicesByTS.resize(setRankByT[T].size());
            for (const auto i : opsInIdOrder) {
                indicesByTS[setOfKey[keys[i]]].push_back(i);
            }
            // A chain's members in one set take the slots they hold among
            // them in position order.
            auto slots = impl::makeVec<std::size_t>(alloc);
            auto members = impl::makeVec<std::uint32_t>(alloc);
            for (auto& setIndices : indicesByTS) {
                for (std::uint32_t net = 0; net < n; ++net) {
                    if (chainOf[net].size() < 2u) {
                        continue;
                    }
                    slots.clear();
                    for (std::size_t s = 0; s < setIndices.size(); ++s) {
                        if (chainIndexOf[setIndices[s]] == net) {
                            slots.push_back(s);
                        }
                    }
                    if (slots.size() < 2u) {
                        continue;
                    }
                    members.clear();
                    for (const auto s : slots) {
                        members.push_back(setIndices[s]);
                    }
                    std::sort(members.begin(), members.end(), [&](std::uint32_t a, std::uint32_t b) {
                        const std::uint32_t pa = firstPositionOf(*ops[a]);
                        const std::uint32_t pb = firstPositionOf(*ops[b]);
                        if (pa != pb) {
                            return pb == kNoRow || (pa != kNoRow && pa < pb);
                        }
                        return impl::pidBefore(ops[a]->pid, ops[b]->pid);
                    });
                    for (std::size_t k = 0; k < slots.size(); ++k) {
                        setIndices[slots[k]] = members[k];
                    }
                }
            }
            for (std::size_t S = 0; S < indicesByTS.size(); ++S) {
                for (const auto i : indicesByTS[S]) {
                    const MLOpRec& rec = *ops[i];
                    const std::uint32_t at = recIndexOf.find(rec.pid)->second;
                    if (recs[at] == &rec) {
                        recTSOs[at].S = static_cast<std::uint16_t>(S);
                        recTSOs[at].O = static_cast<std::uint16_t>(opsByTS[T][S].size());
                    }
                    opsByTS[T][S].push_back(rec);
                }
            }
        }
        // A folded member answers for its representative, an op of `recs`
        // of its graph.
        for (const auto& entry : groupOfMember) {
            recTSOs[recIndexOf.find(entry.first)->second] = recTSOs[recIndexOf.find(groupRep[entry.second])->second];
        }
    }
    // The order the legacy lists the groups' scatters in, which the fused
    // slot claims and the ML joints entries follow.
    std::sort(groupRepsBySet.begin(), groupRepsBySet.end(), [&](const n2io::PersistentId& a, const n2io::PersistentId& b) {
        const auto ia = recIndexOf.find(a);
        const auto ib = recIndexOf.find(b);
        // Never taken - every representative is an op of `recs` - but without
        // it gcc-11 reports -Wnull-dereference on the end iterator.
        if (ia == recIndexOf.end() || ib == recIndexOf.end()) {
            return impl::pidBefore(a, b);
        }
        const MLOpTSO& ta = recTSOs[ia->second];
        const MLOpTSO& tb = recTSOs[ib->second];
        if (ta.T != tb.T || ta.S != tb.S || ta.O != tb.O) {
            if (ta.T != tb.T) {
                return ta.T < tb.T;
            }
            return ta.S != tb.S ? ta.S < tb.S : ta.O < tb.O;
        }
        return impl::pidBefore(a, b);
    });

    // An ML control or a joint attribute no entry of the file writes reads
    // 0.0: what the left-out entry wrote where its input is a null; where it
    // names a control the DNA does not list, whose value the entry wrote, the
    // scatter's Loss entry counts it. A raw, PSD or RBF control holds what
    // its own layer states, not what the left-out entry wrote, and an output
    // a listed entry writes too reads that entry's value in the file: both
    // refuse.
    auto writesAControlOutsideTheMLRangeLeftOut = [&](const MLOpRec& rec) -> bool {
        const auto sources = controlScatterSourceRow(rec.pid);
        const auto controls = controlScatterRow(rec.pid);
        for (n2io::LengthType i = 0; i < sources.length(); ++i) {
            const std::uint16_t rt = sources[i] == kNoRow ? rtIdxFromPid(controls[i]) : static_cast<std::uint16_t>(0xFFFFu);
            if (rt != static_cast<std::uint16_t>(0xFFFFu) && (rt < mlRangeStartRev || rt >= rbfRangeStartRev)) {
                return true;
            }
        }
        return false;
    };
    for (std::size_t T = 0; !leftOutOutputs.empty() && T < graphOps.size(); ++T) {
        for (const auto& rec : graphOps[T]) {
            if (rec.type != dna3::MLOperationType::ControlScatter || !writesAControlOutsideTheMLRangeLeftOut(rec)) {
                continue;
            }
            std::fprintf(stderr,
                         "exportDNAStream: ControlScatter op %u writes a control outside the ML controls from an input "
                         "a Gather leaves out; legacy DNA holds no row for such an input and that control holds what its "
                         "own layer states, not what the entry wrote, so the export refuses\n",
                         rec.pid.ordinal());
            return false;
        }
    }
    std::sort(leftOutOutputs.begin(), leftOutOutputs.end());
    auto writesALeftOutOutput = [&](const MLOpRec& rec) -> bool {
        const auto sources = memberSourceRow(rec);
        for (n2io::LengthType i = 0; i < sources.length(); ++i) {
            if (sources[i] != kNoRow &&
                std::binary_search(leftOutOutputs.begin(), leftOutOutputs.end(), scatterOutputAt(rec, i))) {
                return true;
            }
        }
        return false;
    };
    for (std::size_t T = 0; !leftOutOutputs.empty() && T < graphOps.size(); ++T) {
        for (const auto& rec : graphOps[T]) {
            if (!isScatterKind(rec.type) || !writesALeftOutOutput(rec)) {
                continue;
            }
            std::fprintf(stderr,
                         "exportDNAStream: scatter op %u writes an output that an entry reading an input a Gather "
                         "leaves out writes too; a fragment writes an output from one entry, and legacy DNA holds no row "
                         "for such an input, so the export refuses\n",
                         rec.pid.ordinal());
            return false;
        }
    }

    // A member's row: `member` indexes the group's members.
    struct MemberRow {
        std::uint32_t member;
        n2io::LengthType row;
    };
    // A group's rows by the legacy position they read, from the group's
    // `base`: bucket k is `rows[rowStart[k] .. rowStart[k + 1])`, member then
    // row within it - sized to the group's width and rows, never to members
    // x width.
    struct PositionRows {
        pma::Vector<std::uint32_t> rowStart;
        pma::Vector<MemberRow> rows;

        explicit PositionRows(const pma::PolyAllocator<char>& alloc) :
            rowStart{alloc},
            rows{alloc} {
        }

        // The first row of bucket k whose member is of `type`; nullptr for none.
        // `k` is below the group's width, rowStart.size() - 1.
        const MemberRow* firstAt(std::uint32_t k, const pma::Vector<const MLOpRec*>& members, dna3::MLOperationType type) const {
            assert(!rowStart.empty() && k < rowStart.size() - 1u && "firstAt reads a bucket past the group's width");
            for (std::uint32_t r = rowStart[k]; r < rowStart[k + 1u]; ++r) {
                if (members[rows[r].member]->type == type) {
                    return &rows[r];
                }
            }
            return nullptr;
        }
    };
    // `first` is the lowest position a member reads, `span` one past the
    // highest; both 0 for a group without a row.
    struct GroupLayout {
        std::uint32_t first;
        std::uint32_t base;
        std::uint32_t span;
        PositionRows byPosition;

        explicit GroupLayout(const pma::PolyAllocator<char>& alloc) :
            first{0},
            base{0},
            span{0},
            byPosition{alloc} {
        }

        std::uint32_t width() const {
            return span > base ? span - base : 0u;
        }
    };
    auto positionRowsOf = [&](const ScatterGroup& group, std::uint32_t base, std::uint32_t width) -> PositionRows {
        PositionRows byPosition{alloc};
        auto& rowStart = byPosition.rowStart;
        rowStart.assign(width + 1u, 0u);
        for (const auto* member : group.members) {
            const auto sources = memberSourceRow(*member);
            const auto numRows = memberRowLength(*member);
            for (n2io::LengthType i = 0; i < numRows; ++i) {
                if (sources[i] >= base && sources[i] - base < width) {
                    ++rowStart[sources[i] - base + 1u];
                }
            }
        }
        for (std::uint32_t k = 0; k < width; ++k) {
            rowStart[k + 1u] += rowStart[k];
        }
        byPosition.rows.resize(rowStart[width], MemberRow{0u, 0u});
        // Each row lands at its bucket's start, which then advances to the
        // next bucket's: the starts shift back by one bucket afterwards.
        for (std::uint32_t m = 0; m < group.members.size(); ++m) {
            const auto sources = memberSourceRow(*group.members[m]);
            const auto numRows = memberRowLength(*group.members[m]);
            for (n2io::LengthType i = 0; i < numRows; ++i) {
                if (sources[i] >= base && sources[i] - base < width) {
                    byPosition.rows[rowStart[sources[i] - base]++] = MemberRow{m, i};
                }
            }
        }
        for (std::uint32_t k = width; k > 0u; --k) {
            rowStart[k] = rowStart[k - 1u];
        }
        rowStart[0] = 0u;
        return byPosition;
    };
    auto layoutOf = [&](const ScatterGroup& group, std::uint32_t base) -> GroupLayout {
        GroupLayout layout{alloc};
        layout.first = kNoRow;
        layout.base = base;
        for (const auto* member : group.members) {
            const Extent extent = extentOf(*member);
            layout.first = std::min(layout.first, extent.first);
            layout.span = std::max(layout.span, extent.span);
        }
        if (layout.first == kNoRow) {
            layout.first = 0;
        }
        layout.byPosition = positionRowsOf(group, base, layout.width());
        return layout;
    };

    // Per scatter op the derived sets emit (a group through its
    // representative), its legacy parameter count - its rows for an
    // ungrouped ControlScatter op, the positions from its members' first
    // to one past their last for a group - and its offset: the position of
    // its first legacy parameter in the output vector of its first Network
    // dependency the file lists, as visitConcatenatedScatters reads an
    // exported graph (0 for a scatter no Network op feeds). Every
    // dependency entry naming a Network op appends the parameters once; the
    // rows read the last copy, where the evaluator's last write stands.
    auto legacyWidthOf = [&](const MLOpRec& rec) -> std::uint32_t {
        const auto g = groupOfRep(rec.pid);
        if (g == kNoGroup) {
            return static_cast<std::uint32_t>(
                std::min(controlScatterSourceRow(rec.pid).length(), controlScatterRow(rec.pid).length()));
        }
        std::uint32_t first = kNoRow;
        std::uint32_t span = 0;
        for (const auto* member : groups[g].members) {
            const Extent extent = extentOf(*member);
            first = std::min(first, extent.first);
            span = std::max(span, extent.span);
        }
        return span > first ? span - first : 0u;
    };
    auto concatenationOffsetOf = impl::makeHashed<impl::PidIndexMap>(alloc);
    for (std::size_t T = 0; T < opsByTS.size(); ++T) {
        for (std::size_t Sm = 0; Sm < opsByTS[T].size(); ++Sm) {
            for (std::size_t Om = 0; Om < opsByTS[T][Sm].size(); ++Om) {
                const MLOpRec& mlp = opsByTS[T][Sm][Om];
                if (mlp.type != dna3::MLOperationType::Network) {
                    continue;
                }
                std::uint32_t running = 0;
                for (std::size_t S = Sm + 1u; S < opsByTS[T].size(); ++S) {
                    for (std::size_t O = 0; O < opsByTS[T][S].size(); ++O) {
                        const MLOpRec& rec = opsByTS[T][S][O];
                        if (!isScatterKind(rec.type)) {
                            continue;
                        }
                        const auto deps = depRowOf(rec);
                        std::uint32_t entries = 0;
                        for (std::uint32_t d = 0; d < deps.length(); ++d) {
                            entries += deps[d] == mlp.pid ? 1u : 0u;
                        }
                        if (entries == 0u) {
                            continue;
                        }
                        // Positions index the legacy runtime buffer, so the
                        // concatenation saturates at kMLOutputPositionSpan: nothing
                        // past it is read, the gates below refuse.
                        const std::uint64_t width = legacyWidthOf(rec);
                        const std::uint32_t net = firstListedDependencyOf(rec, T, dna3::MLOperationType::Network);
                        if (net != kNotListed && recs[net]->pid == mlp.pid) {
                            const std::uint64_t offset = running + (entries - 1u) * width;
                            const std::uint32_t position =
                                static_cast<std::uint32_t>(std::min<std::uint64_t>(kMLOutputPositionSpan, offset));
                            concatenationOffsetOf.emplace(rec.pid, position);
                        }
                        running =
                            static_cast<std::uint32_t>(std::min<std::uint64_t>(kMLOutputPositionSpan, running + entries * width));
                    }
                }
            }
        }
    }
    auto offsetOf = [&](n2io::PersistentId pid) -> std::uint32_t {
        const auto it = concatenationOffsetOf.find(pid);
        return it == concatenationOffsetOf.end() ? 0u : it->second;
    };

    // The legacy ML control space and every group's output positions from
    // its offset. Position k of a group names the ControlScatter twin's
    // control when a twin row reads k, else a fused control: the
    // TransformScatter rows reading k take the next unclaimed null slot of
    // the recorded DNA order - groups in the legacy (set, op) order,
    // positions ascending, the order the import requires of the legacy
    // fused slots -
    // under the name recorded at that slot, else a fresh slot appended to
    // the space. A position no member reads, or one before the offset,
    // refuses the export: legacy DNA cannot skip a network output (the
    // outputs behind it would land one control earlier) and writes a
    // scatter's outputs from where the scatters before it end.
    const std::uint16_t kNoControl = 0xFFFFu;
    auto slotNames = impl::makeVec<impl::String>(alloc);
    pma::Vector<std::uint8_t> slotClaimed(mlOrder.size(), std::uint8_t{0}, alloc);
    {
        auto nameIndexOfPid = impl::makeHashed<impl::PidIndexMap>(alloc);
        auto controlNames = impl::makeVec<impl::String>(alloc);
        for (std::uint32_t L = 0; L < numChunks; ++L) {
            const auto view = fragment.mlControls(static_cast<std::uint32_t>(L));
            const auto ids = view.ids();
            const auto names = view.names();
            for (std::uint32_t i = 0; i < ids.length() && i < names.length(); ++i) {
                const auto nm = names[i];
                const std::uint32_t index = static_cast<std::uint32_t>(controlNames.size());
                if (nameIndexOfPid.emplace(ids[i], index).second) {
                    controlNames.push_back(impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc));
                }
            }
        }
        auto recordedNames = impl::makeVec<impl::String>(alloc);
        formatListOrder(fragment, Format::DNA, dna3::objects::MLControl, alloc, &recordedNames);
        for (std::size_t i = 0; i < mlOrder.size(); ++i) {
            const auto it = nameIndexOfPid.find(mlOrder[i]);
            if (it != nameIndexOfPid.end()) {
                slotNames.push_back(controlNames[it->second]);
            } else {
                slotNames.push_back(i < recordedNames.size() ? recordedNames[i] : impl::makeString("", 0u, alloc));
            }
            slotClaimed[i] = mlOrder[i] == n2io::PersistentId{} ? 0u : 1u;
        }
    }
    const auto jointNames = legacyJointNames(fragment, alloc);
    std::size_t nextNullSlot = 0;
    // The next null slot, -1 for none: an output `writes` it, a left-out one
    // does not, and the slot exports unwritten, no output behind it taking it.
    auto claimNullSlot = [&](bool writes) -> std::int32_t {
        while (nextNullSlot < slotClaimed.size() && slotClaimed[nextNullSlot] != 0u) {
            ++nextNullSlot;
        }
        if (nextNullSlot >= slotClaimed.size()) {
            return -1;
        }
        slotClaimed[nextNullSlot] = writes ? 1u : 0u;
        return static_cast<std::int32_t>(nextNullSlot++);
    };
    // ML slot per position; kNoControl where the twin's control is outside
    // the ML flavour.
    using GroupPositions = pma::Vector<std::uint16_t>;
    auto groupPositions = impl::makeVec<GroupPositions>(alloc);  // parallel to `groups`
    groupPositions.resize(groups.size());
    auto groupRowsByPosition = impl::makeVec<PositionRows>(alloc);  // parallel to `groups`
    groupRowsByPosition.reserve(groups.size());
    for (std::size_t g = 0; g < groups.size(); ++g) {
        groupRowsByPosition.emplace_back(alloc);
    }
    std::size_t freshSlots = 0;
    for (const auto repPid : groupRepsBySet) {
        const auto g = groupOfRep(repPid);
        assert(g != kNoGroup && "groupRepsBySet names a rep without a group");
        if (g == kNoGroup) {
            continue;
        }
        const auto& group = groups[g];
        const std::uint32_t offset = offsetOf(repPid);
        GroupLayout layout = layoutOf(group, offset);
        if (layout.first < offset) {
            std::fprintf(stderr,
                         "exportDNAStream: the scatter group of op %u reads position %u, before its offset %u "
                         "in the network's output concatenation (the parameters of the scatters before it); legacy DNA "
                         "writes a scatter's outputs from that offset, so the export refuses\n",
                         repPid.ordinal(),
                         static_cast<unsigned>(layout.first),
                         static_cast<unsigned>(offset));
            return false;
        }
        // The control a position's twin rows write: a network output writes
        // one control in legacy DNA, so two twin rows of the group reading
        // one position for different controls refuse the export.
        pma::Vector<n2io::PersistentId> controlAt(layout.width(), n2io::PersistentId{}, alloc);
        for (const auto* member : group.members) {
            if (member->type != dna3::MLOperationType::ControlScatter) {
                continue;
            }
            const auto sources = controlScatterSourceRow(member->pid);
            const auto controls = controlScatterRow(member->pid);
            const auto rows = std::min(sources.length(), controls.length());
            for (n2io::LengthType i = 0; i < rows; ++i) {
                if (sources[i] < offset || sources[i] >= layout.span || controls[i] == n2io::PersistentId{}) {
                    continue;
                }
                n2io::PersistentId& control = controlAt[sources[i] - offset];
                if (control == n2io::PersistentId{}) {
                    control = controls[i];
                    continue;
                }
                if (!(control == controls[i])) {
                    std::fprintf(stderr,
                                 "exportDNAStream: output position %u of the scatter group of op %u is written "
                                 "to two controls (ordinals %u and %u); legacy DNA writes a network output to one control, so "
                                 "the export refuses\n",
                                 static_cast<unsigned>(sources[i]),
                                 repPid.ordinal(),
                                 control.ordinal(),
                                 controls[i].ordinal());
                    return false;
                }
            }
        }
        // The stored rows of the group's left-out TransformScatter entries
        // whose position no twin control holds, ascending: each claims the
        // null slot it held among the group's outputs.
        pma::Vector<std::uint32_t> leftOutRows(alloc);
        for (std::size_t m = 0; anyInputLeftOut && m < group.members.size(); ++m) {
            const auto sources = memberSourceRow(*group.members[m]);
            const auto rows = memberRowLength(*group.members[m]);
            for (n2io::LengthType i = 0; i < rows; ++i) {
                if (sources[i] == kNoRow && group.members[m]->type == dna3::MLOperationType::TransformScatter) {
                    leftOutRows.push_back(sources.row[i]);
                }
            }
        }
        std::sort(leftOutRows.begin(), leftOutRows.end());
        leftOutRows.erase(std::unique(leftOutRows.begin(), leftOutRows.end()), leftOutRows.end());
        for (std::size_t m = 0; !leftOutRows.empty() && m < group.members.size(); ++m) {
            const auto sources = memberSourceRow(*group.members[m]);
            const auto controls = group.members[m]->type == dna3::MLOperationType::ControlScatter
                                      ? controlScatterRow(group.members[m]->pid)
                                      : n2io::Buffer<const n2io::PersistentId>{};
            for (n2io::LengthType i = 0; i < std::min(sources.length(), controls.length()); ++i) {
                const auto twin = std::lower_bound(leftOutRows.begin(), leftOutRows.end(), sources.row[i]);
                if (sources[i] == kNoRow && !(controls[i] == n2io::PersistentId{}) && twin != leftOutRows.end() &&
                    *twin == sources.row[i]) {
                    leftOutRows.erase(twin);
                }
            }
        }
        std::size_t nextLeftOutRow = 0u;
        GroupPositions positions(layout.width(), kNoControl, alloc);
        // A TransformScatter member's output joints and attributes, read
        // once for the group's positions.
        auto memberJoints = impl::makeVec<n2io::Buffer<const n2io::PersistentId>>(alloc);
        auto memberAttrs = impl::makeVec<n2io::Buffer<const dna3::JointAttribute>>(alloc);
        memberJoints.resize(group.members.size());
        memberAttrs.resize(group.members.size());
        for (std::size_t m = 0; m < group.members.size(); ++m) {
            if (group.members[m]->type == dna3::MLOperationType::TransformScatter) {
                memberJoints[m] = transformJointRow(group.members[m]->pid);
                memberAttrs[m] = transformAttrRow(group.members[m]->pid);
            }
        }
        for (std::uint32_t k = 0; k < layout.width(); ++k) {
            const n2io::PersistentId control = controlAt[k];
            if (!(control == n2io::PersistentId{})) {
                const auto it = mlCtrlPidToGlobal.find(control);
                if (it != mlCtrlPidToGlobal.end()) {
                    positions[k] = it->second;
                }
                // A twin control outside the ML flavour keeps its own range;
                // the position resolves through rtIdxFromPid below.
                continue;
            }
            const MemberRow* first = layout.byPosition.firstAt(k, group.members, dna3::MLOperationType::TransformScatter);
            if (first != nullptr) {
                const auto row = first->row;
                for (; nextLeftOutRow < leftOutRows.size() &&
                       leftOutRows[nextLeftOutRow] < memberSourceRow(*group.members[first->member]).row[row];
                     ++nextLeftOutRow) {
                    claimNullSlot(false);
                }
                std::int32_t slot = claimNullSlot(true);
                // A slot with no recorded name takes the derived one.
                if (slot < 0 || slotNames[static_cast<std::size_t>(slot)].empty()) {
                    const auto& joints = memberJoints[first->member];
                    const auto& attrs = memberAttrs[first->member];
                    const auto nameAt = jointNames.find(joints[row]);
                    const char* jointName = nameAt != jointNames.end() ? nameAt->second.c_str() : "";
                    const auto name = mlStandInName(jointName, entryAt(attrs, row, dna3::JointAttribute::Invalid), alloc);
                    if (slot < 0) {
                        slot = static_cast<std::int32_t>(slotNames.size());
                        slotNames.push_back(name);
                        ++freshSlots;
                    } else {
                        slotNames[static_cast<std::size_t>(slot)] = name;
                    }
                }
                positions[k] = static_cast<std::uint16_t>(slot);
            }
            if (positions[k] == kNoControl) {
                std::fprintf(stderr,
                             "exportDNAStream: output position %u of the scatter group of op %u is read by "
                             "no op of the group; legacy DNA has no control for it and cannot skip a network output, so the "
                             "export refuses\n",
                             static_cast<unsigned>(offset + k),
                             repPid.ordinal());
                return false;
            }
        }
        for (; nextLeftOutRow < leftOutRows.size(); ++nextLeftOutRow) {
            claimNullSlot(false);
        }
        groupPositions[g] = std::move(positions);
        groupRowsByPosition[g] = std::move(layout.byPosition);
    }
    // A ControlScatter op outside any group is a legacy scatter on its own,
    // whose output list is positional: its n rows not left out must read the n
    // positions from its offset, each once.
    for (std::size_t T = 0; T < graphOps.size(); ++T) {
        for (const auto& rec : graphOps[T]) {
            if (rec.type != dna3::MLOperationType::ControlScatter || groupOfMember.find(rec.pid) != groupOfMember.end()) {
                continue;
            }
            const auto sources = controlScatterSourceRow(rec.pid);
            const auto entries = std::min(sources.length(), controlScatterRow(rec.pid).length());
            const auto rows = entries - sources.leftOutEntries();
            const std::uint32_t offset = offsetOf(rec.pid);
            pma::Vector<std::uint8_t> read(static_cast<std::size_t>(rows), std::uint8_t{0}, alloc);
            for (n2io::LengthType i = 0; i < entries; ++i) {
                if (sources[i] == kNoRow) {
                    continue;
                }
                if (sources[i] < offset || sources[i] - offset >= rows || read[sources[i] - offset] != 0u) {
                    std::fprintf(stderr,
                                 "exportDNAStream: ControlScatter op %u reads position %u, outside its span "
                                 "%u..%u of the network's output concatenation or twice; legacy DNA lists a scatter's outputs "
                                 "by position from where the scatters before it end and cannot skip one, so the export "
                                 "refuses\n",
                                 rec.pid.ordinal(),
                                 static_cast<unsigned>(sources[i]),
                                 static_cast<unsigned>(offset),
                                 static_cast<unsigned>(rows == 0u ? offset : offset + rows - 1u));
                    return false;
                }
                read[sources[i] - offset] = 1u;
            }
        }
    }
    if (freshSlots != 0u && !rbfCtrlPidToGlobal.empty()) {
        // The behavior and RBF layers numbered the RBF controls behind
        // the recorded ML slots before this pass; appending would shift them.
        std::fprintf(stderr,
                     "exportDNAStream: %u TransformScatter outputs take ML control slots appended after "
                     "the recorded ones and the rig carries RBF controls, whose runtime-buffer indices the other "
                     "layers already wrote; the export refuses\n",
                     static_cast<unsigned>(freshSlots));
        return false;
    }
    if (freshSlots != 0u) {
        char note[224];
        std::snprintf(note,
                      sizeof(note),
                      "machineLearnedBehavior/TransformScatter outputs: %u have no recorded legacy control; the export "
                      "assigns them fresh ML controls named CTRL_ML_<joint>.<attribute> after the recorded ones",
                      static_cast<unsigned>(freshSlots));
        addNote(report, Report::Code::MLScatterOutputsWithoutRecordedControl, note);
    }
    // An unclaimed slot the record names exports under that name; one the
    // record does not name exports without one - the note counts both.
    std::size_t unclaimed = 0;
    std::size_t unnamed = 0;
    for (std::size_t i = 0; i < slotClaimed.size(); ++i) {
        if (slotClaimed[i] == 0u) {
            ++unclaimed;
            if (slotNames[i].empty()) {
                ++unnamed;
            }
        }
    }
    if (unclaimed != 0u) {
        char note[256];
        std::snprintf(note,
                      sizeof(note),
                      "machineLearnedBehavior/ML control slots: %u recorded slots have no TransformScatter output left; "
                      "they export unwritten, %u under their recorded names and %u without a name",
                      static_cast<unsigned>(unclaimed),
                      static_cast<unsigned>(unclaimed - unnamed),
                      static_cast<unsigned>(unnamed));
        addNote(report, Report::Code::MLControlSlotsWithoutScatterOutput, note);
    }
    if (slotNamesOnly != nullptr) {
        *slotNamesOnly = std::move(slotNames);
        return true;
    }
    dna::MachineLearnedBehaviorWriter& legacy = *legacyWriter;
    dna::MachineLearnedBehaviorExtWriter& ext = *extWriter;
    const std::uint16_t numMLControls = static_cast<std::uint16_t>(slotNames.size());
    for (std::uint16_t i = numMLControls; i-- > 0;) {
        legacy.setMLControlName(i, slotNames[i].c_str());
    }
    auto noteGatherInputsLeftOut = [&](n2io::PersistentId op, const GatherInputs& inputs) {
        if (inputs.leftOut.empty()) {
            return;
        }
        char note[192];
        std::snprintf(note,
                      sizeof(note),
                      "machineLearnedBehavior/Gather operation %u: %u input(s) name no legacy control; left out",
                      static_cast<unsigned>(op.ordinal()),
                      static_cast<unsigned>(inputs.leftOut.size()));
        addNote(report, Report::Code::MLGatherInputsNameNoDNAControl, note);
    };
    // The one count of the dependencies the file leaves out, whichever sets
    // it writes (derived, mirror, a folded scatter's representative).
    auto numDependenciesLeftOut = [&](std::size_t T, const MLOpRec& rec) -> std::uint32_t {
        const auto depRow = depRowOf(rec);
        std::uint32_t numLeftOut = 0u;
        for (std::uint32_t k = 0; k < depRow.length(); ++k) {
            numLeftOut += listedDependencyOf(T, depRow[k]) == kNotListed ? 1u : 0u;
        }
        return numLeftOut;
    };
    for (std::size_t T = 0; T < graphOps.size(); ++T) {
        for (const auto& rec : graphOps[T]) {
            const std::uint32_t numLeftOut = numDependenciesLeftOut(T, rec);
            if (numLeftOut != 0u) {
                noteDependenciesLeftOut(report, rec.type, rec.pid, numLeftOut);
            }
        }
    }
    for (std::size_t T = 0; anyInputLeftOut && T < graphOps.size(); ++T) {
        for (const auto& rec : graphOps[T]) {
            const n2io::LengthType leftOut = isScatterKind(rec.type) ? memberSourceRow(rec).leftOutEntries() : 0u;
            if (leftOut == 0u) {
                continue;
            }
            char note[192];
            std::snprintf(note,
                          sizeof(note),
                          "machineLearnedBehavior/%s operation %u: %u output(s) read an input a Gather leaves out; left out",
                          mlOperationTypeName(rec.type),
                          static_cast<unsigned>(rec.pid.ordinal()),
                          static_cast<unsigned>(leftOut));
            addNote(report, Report::Code::MLGatherInputsNameNoDNAControl, note);
        }
    }
    // The twin's control reading position k of a group, if any.
    auto twinControlAt = [&](const ScatterGroup& group, const PositionRows& byPosition, std::uint32_t k) -> n2io::PersistentId {
        const MemberRow* twin = byPosition.firstAt(k, group.members, dna3::MLOperationType::ControlScatter);
        return twin == nullptr ? n2io::PersistentId{} : controlScatterRow(group.members[twin->member]->pid)[twin->row];
    };
    // A group's legacy scatter output list into `out`: runtime-buffer
    // indices by position from the group's offset (a twin control outside
    // the ML flavour through rtIdxFromPid). Legacy DNA names a control per
    // output position and cannot skip one, so a position whose control the
    // rig does not carry refuses the export, with the verdict.
    auto groupOutputIndices = [&](n2io::PersistentId repPid, pma::Vector<std::uint16_t>& out) -> bool {
        out.clear();
        const auto g = groupOfRep(repPid);
        if (g == kNoGroup) {
            return true;
        }
        const auto& positions = groupPositions[g];
        for (std::uint32_t k = 0; k < positions.size(); ++k) {
            if (positions[k] != kNoControl) {
                out.push_back(static_cast<std::uint16_t>(mlRangeStartRev + positions[k]));
                continue;
            }
            const auto rt = rtIdxFromPid(twinControlAt(groups[g], groupRowsByPosition[g], k));
            if (rt == static_cast<std::uint16_t>(0xFFFFu)) {
                std::fprintf(stderr,
                             "exportDNAStream: the scatter group of op %u writes position %u to no control the "
                             "rig carries; legacy DNA names a control per output position and cannot skip one, so the export "
                             "refuses\n",
                             repPid.ordinal(),
                             static_cast<unsigned>(offsetOf(repPid) + k));
                return false;
            }
            out.push_back(rt);
        }
        return true;
    };
    // A ControlScatter op outside any group: its controls by position from
    // its offset, under the same rule.
    auto controlScatterOutputIndices = [&](n2io::PersistentId target, pma::Vector<std::uint16_t>& out) -> bool {
        out.clear();
        const auto row = controlScatterRow(target);
        const auto sources = controlScatterSourceRow(target);
        const auto entries = std::min(row.length(), sources.length());
        const auto leftOut = sources.leftOutEntries();
        if (leftOut > entries) {
            std::fprintf(stderr,
                         "exportDNAStream: scatter op %u carries %u left-out positions for %u outputs; the export "
                         "refuses\n",
                         target.ordinal(),
                         static_cast<unsigned>(leftOut),
                         static_cast<unsigned>(entries));
            return false;
        }
        const auto rows = entries - leftOut;
        const std::uint32_t offset = offsetOf(target);
        pma::Vector<n2io::PersistentId> byPosition(static_cast<std::size_t>(rows), n2io::PersistentId{}, alloc);
        for (n2io::LengthType i = 0; i < entries; ++i) {
            if (sources[i] >= offset && sources[i] - offset < rows) {
                byPosition[sources[i] - offset] = row[i];
            }
        }
        for (std::size_t k = 0; k < rows; ++k) {
            const auto rt = rtIdxFromPid(byPosition[k]);
            if (rt == static_cast<std::uint16_t>(0xFFFFu)) {
                std::fprintf(stderr,
                             "exportDNAStream: ControlScatter op %u writes position %u to no control the rig "
                             "carries; legacy DNA names a control per output position and cannot skip one, so the export "
                             "refuses\n",
                             target.ordinal(),
                             static_cast<unsigned>(offset + k));
                return false;
            }
            out.push_back(rt);
        }
        return true;
    };
    // The legacy output list of a scatter op the derived sets emit.
    auto scatterOutputIndices = [&](n2io::PersistentId pid, pma::Vector<std::uint16_t>& out) -> bool {
        return groupOfRep(pid) != kNoGroup ? groupOutputIndices(pid, out) : controlScatterOutputIndices(pid, out);
    };

    std::size_t numLogicalScatters = groups.size();
    for (std::size_t T = 0; T < graphOps.size(); ++T) {
        for (const auto& rec : graphOps[T]) {
            if (rec.type == dna3::MLOperationType::ControlScatter && groupOfMember.find(rec.pid) == groupOfMember.end()) {
                ++numLogicalScatters;
            }
        }
    }

    // A joint's active LODs, ascending.
    ActivityByPid jointActivityOf{alloc};
    for (std::uint32_t L = 0; L < listedUnitIdSpan(fragment, Format::DNA); ++L) {
        const auto ids = fragment.joints(L).ids();
        const auto activity = activityOf(fragment, dna3::units::jointIdTable, L, numLODs, alloc);
        for (std::uint32_t i = 0; i < ids.length(); ++i) {
            jointActivityOf.insert(ids[i], activity);
        }
    }
    auto activeAt = [](const pma::Vector<n2io::UnitId>& lods, n2io::UnitId L) -> bool {
        return std::binary_search(lods.begin(), lods.end(), L);
    };
    // A scatter group re-emits as the mirror's one scatter (every output
    // computed wherever the net runs) when that reading loses nothing: each
    // ControlScatter member runs exactly where the MLP does, and each
    // TransformScatter member runs nowhere the MLP does not and everywhere
    // the MLP does that one of its rows' joints is resident - an output
    // whose joint is absent lands nowhere, so computing it there changes
    // nothing.
    auto mirrorGroup = [&](const ScatterGroup& group, const MLOpRec& mlp) -> bool {
        for (const auto* member : group.members) {
            if (member->type == dna3::MLOperationType::ControlScatter) {
                if (member->activeLods != mlp.activeLods) {
                    return false;
                }
                continue;
            }
            for (const auto L : member->activeLods) {
                if (!activeAt(mlp.activeLods, L)) {
                    return false;
                }
            }
            const auto joints = transformJointRow(member->pid);
            for (std::uint32_t k = 0; k < joints.length(); ++k) {
                const auto* jointLods = jointActivityOf.find(joints[k]);
                if (jointLods == nullptr) {
                    continue;
                }
                for (const auto L : *jointLods) {
                    if (activeAt(mlp.activeLods, L) && !activeAt(member->activeLods, L)) {
                        return false;
                    }
                }
            }
        }
        return true;
    };

    // The legacy-mirror predicate over the DNA3 views, keyed by the MLP's
    // net (the derived order follows table order, not net order). Real Ext
    // skips the legacy per-net I/O indices; the per-LOD network list is
    // emitted either way. A net's scatter is one ungrouped ControlScatter
    // row of its own rank by id, or one scatter group the mirror's reading
    // keeps whole.
    struct MLMirrorNet {
        const MLOpRec* g;
        const MLOpRec* m;
        const MLOpRec* s;
    };
    auto mirrorNets = impl::makeVec<MLMirrorNet>(alloc);
    mirrorNets.resize(numNets, MLMirrorNet{nullptr, nullptr, nullptr});
    bool isExtMode = graphPidsByT.size() != 1u || numNets == 0u || gatherOpsById.size() < numNets || numLogicalScatters < numNets;
    if (!isExtMode) {
        auto derivedOps = impl::makeVec<const MLOpRec*>(alloc);
        auto derivedOpIndexOf = impl::makeHashed<impl::PidIndexMap>(alloc);
        std::size_t total = 0;
        for (std::size_t S = 0; S < opsByTS[0].size(); ++S) {
            for (std::size_t O = 0; O < opsByTS[0][S].size(); ++O) {
                const std::uint32_t index = static_cast<std::uint32_t>(derivedOps.size());
                if (derivedOpIndexOf.emplace(opsByTS[0][S][O].pid, index).second) {
                    derivedOps.push_back(&opsByTS[0][S][O]);
                }
                ++total;
            }
        }
        // The derived op the one dependency of `rec` that is no null names;
        // null where none or several are, or no derived op.
        auto onlyNamedDependencyOf = [&](const MLOpRec& rec) -> const MLOpRec* {
            const auto depRow = depRowOf(rec);
            const n2io::LengthType only = onlyNonNull(depRow);
            const auto it = only < depRow.length() ? derivedOpIndexOf.find(depRow[only]) : derivedOpIndexOf.end();
            return it == derivedOpIndexOf.end() ? nullptr : derivedOps[it->second];
        };
        isExtMode = total != static_cast<std::size_t>(numNets) * 3u;
        for (std::size_t o = 0; o < derivedOps.size() && !isExtMode; ++o) {
            const MLOpRec& rec = *derivedOps[o];
            if (rec.type == dna3::MLOperationType::Network) {
                const std::size_t net = legacyNetworks.networkOf(rec.pid);
                const MLOpRec* gatherOp = onlyNamedDependencyOf(rec);
                if (net == numNets || mirrorNets[net].m != nullptr || gatherOp == nullptr) {
                    isExtMode = true;
                    continue;
                }
                const MLOpRec& g = *gatherOp;
                const std::uint16_t n = static_cast<std::uint16_t>(net);
                isExtMode = g.type != dna3::MLOperationType::Gather || nextNonNull(depRowOf(g), 0u) != depRowOf(g).length() ||
                            !(g.pid == gatherOpsById[n]) || g.activeLods != rec.activeLods || mirrorNets[n].g != nullptr;
                mirrorNets[n].g = &g;
                mirrorNets[n].m = &rec;
            } else if (isScatterKind(rec.type)) {
                const MLOpRec* mlpOp = onlyNamedDependencyOf(rec);
                const std::size_t net = mlpOp != nullptr && mlpOp->type == dna3::MLOperationType::Network
                                            ? legacyNetworks.networkOf(mlpOp->pid)
                                            : numNets;
                if (net == numNets || mirrorNets[net].s != nullptr) {
                    isExtMode = true;
                    continue;
                }
                const std::uint16_t n = static_cast<std::uint16_t>(net);
                const auto g = groupOfRep(rec.pid);
                if (g != kNoGroup) {
                    isExtMode = !mirrorGroup(groups[g], *mlpOp);
                } else {
                    const bool rankable = controlScatterOpsById.size() == numNets;
                    isExtMode = (rankable && !(rec.pid == controlScatterOpsById[n])) || rec.activeLods != mlpOp->activeLods;
                }
                mirrorNets[n].s = &rec;
            } else if (rec.type != dna3::MLOperationType::Gather) {
                isExtMode = true;
            }
        }
        for (std::size_t n = 0; n < numNets && !isExtMode; ++n)
            isExtMode = mirrorNets[n].g == nullptr || mirrorNets[n].m == nullptr || mirrorNets[n].s == nullptr;
    }

    // Per-LOD active network list - dna carries it alongside EITHER graph
    // shape, so both branches recover it from the op rows' activity.
    // Legacy mirror: each net's MLP op, walked in ascending net order, so
    // each LOD's list comes out ascending. Real Ext: every Network op of
    // every set is a net - gather from ALL sets, then sort.
    auto legacyPerLodNets = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);
    legacyPerLodNets.resize(numLODs);
    if (!isExtMode) {
        for (std::uint16_t n = 0; n < numNets; ++n) {
            const auto& active = mirrorNets[n].m->activeLods;
            for (std::size_t k = 0; k < active.size(); ++k)
                legacyPerLodNets[active[k]].push_back(n);
        }
    } else {
        for (std::size_t T = 0; T < opsByTS.size(); ++T) {
            for (std::size_t S = 0; S < opsByTS[T].size(); ++S) {
                for (std::size_t o = 0; o < opsByTS[T][S].size(); ++o) {
                    const auto& rec = opsByTS[T][S][o];
                    const std::size_t n = legacyNetworks.networkOf(rec.pid);
                    if (n == numNets)
                        continue;
                    for (std::size_t k = 0; k < rec.activeLods.size(); ++k)
                        legacyPerLodNets[rec.activeLods[k]].push_back(static_cast<std::uint16_t>(n));
                }
            }
        }
        for (std::size_t L = 0; L < legacyPerLodNets.size(); ++L) {
            auto& lst = legacyPerLodNets[L];
            std::sort(lst.begin(), lst.end());
        }
    }
    // Netless ext rigs stay silent (the helper writes empty lists, not
    // nothing); legacy mode emits unconditionally as before.
    if (!isExtMode || numNets != 0u) {
        emitLODIndicesWithDedup(
            legacyPerLodNets,
            finestLOD,
            [&](std::uint16_t idx, const std::uint16_t* data, std::uint16_t numIndices) {
                legacy.setNeuralNetworkIndices(idx, data, numIndices);
            },
            [&](std::uint16_t lod, std::uint16_t idx) { legacy.setLODNeuralNetworkMapping(lod, idx); });
    }

    // Per-network I/O indices: the inputs the Gathers list, the outputs from
    // the scatter groups / rows; the mirror's Gather / Scatter op parameters
    // are emitted from them too.
    auto netOutputIndices = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);
    netOutputIndices.resize(numNets);
    if (!isExtMode) {
        for (std::size_t i = std::min(gatherOpsById.size(), static_cast<std::size_t>(numNets)); i-- > 0;) {
            const GatherInputs& inputs = gatherInputsOf(gatherOpsById[i]);
            noteGatherInputsLeftOut(gatherOpsById[i], inputs);
            legacy.setNeuralNetworkInputIndices(static_cast<std::uint16_t>(i),
                                                inputs.indices.data(),
                                                static_cast<std::uint16_t>(inputs.indices.size()));
        }
        for (std::uint16_t n = 0; n < numNets; ++n) {
            const MLOpRec& rec = *mirrorNets[n].s;
            if (!scatterOutputIndices(rec.pid, netOutputIndices[n])) {
                return false;
            }
            // The list may be shorter than the output layer: a trailing
            // output no scatter reads stays unwritten.
            legacy.setNeuralNetworkOutputIndices(n,
                                                 netOutputIndices[n].data(),
                                                 static_cast<std::uint16_t>(netOutputIndices[n].size()));
        }
    }

    // Network layers, emitted by global index: a layer's activation is its
    // first part's, its biases and weights its parts' in row order.
    {
        for (std::uint16_t n = numNets; n-- > 0;) {
            for (std::uint32_t l = static_cast<std::uint32_t>(legacyNetworks.numLayers(n)); l-- > 0u;) {
                const auto layer = legacyNetworks.part(n, l, 0u);
                legacy.setNeuralNetworkLayerActivationFunction(static_cast<std::uint16_t>(n),
                                                               static_cast<std::uint16_t>(l),
                                                               activationFunctionFromDNA3(layer.activationFunction()));
                const auto ap = layer.activationParams();
                N2IO_IGNORE_USELESS_CAST_PUSH
                pma::Vector<float> apVec(static_cast<std::size_t>(ap.length()), float{}, alloc);
                N2IO_IGNORE_USELESS_CAST_POP
                for (std::uint32_t k = 0; k < ap.length(); ++k)
                    apVec[k] = ap[k];
                legacy.setNeuralNetworkLayerActivationFunctionParameters(static_cast<std::uint16_t>(n),
                                                                         static_cast<std::uint16_t>(l),
                                                                         apVec.data(),
                                                                         static_cast<std::uint16_t>(apVec.size()));
                auto biVec = impl::makeVec<float>(alloc);
                auto wtVec = impl::makeVec<float>(alloc);
                const pma::Vector<DependencyRows>& leftOut = l == 0u && anyInputLeftOut ? firstLayerLeftOut[n] : noLeftOutColumns;
                for (std::size_t k = 0; k < legacyNetworks.numParts(n, l); ++k) {
                    const auto part = legacyNetworks.part(n, l, k);
                    const auto bi = part.biases();
                    const n2io::LengthType biasesLength = bi.length();
                    for (n2io::LengthType b = 0; b < biasesLength; ++b)
                        biVec.push_back(bi[b]);
                    appendWeights(part, leftOut, wtVec);
                }
                legacy.setNeuralNetworkLayerBiases(static_cast<std::uint16_t>(n),
                                                   static_cast<std::uint16_t>(l),
                                                   biVec.data(),
                                                   static_cast<std::uint32_t>(biVec.size()));
                legacy.setNeuralNetworkLayerWeights(static_cast<std::uint16_t>(n),
                                                    static_cast<std::uint16_t>(l),
                                                    wtVec.data(),
                                                    static_cast<std::uint32_t>(wtVec.size()));
            }
        }
    }

    // Mesh regions + per-region network membership. Rows live in their
    // meshes' chunks; the ordinal-sorted chunk union restores the global
    // (mesh, region) assignment order, so per-mesh position recovers r.
    {
        auto regionRefs = impl::makeVec<MLRowRef>(alloc);
        for (std::uint32_t chunk = 0; chunk < numChunks; ++chunk) {
            const auto ids = fragment.meshRegions(chunk).ids();
            for (std::uint32_t i = 0; i < ids.length(); ++i)
                regionRefs.push_back({ids[i], static_cast<std::uint16_t>(chunk), i});
        }
        std::sort(regionRefs.begin(), regionRefs.end(), byId);

        // Mesh numbering matches the DNA export (RDF-only slots skipped).
        const auto meshPidToGlobalAtLod0 = buildDNAMeshPidToGlobal(fragment, alloc);

        // A region of a mesh past the units DNA's mesh list numbers leaves
        // with the networks' membership of it.
        const auto meshChunks = objectChunks(fragment, dna3::objects::Mesh, alloc);
        const n2io::UnitId meshUnitIdSpan = numberedUnitIdSpan(fragment, Format::DNA, dna3::objects::Mesh);
        impl::DroppedIndices unnumberedRegions;
        auto regionRefsByMeshGlobal = impl::makeVec<pma::Vector<std::uint32_t>>(alloc);
        regionRefsByMeshGlobal.resize(numMeshes);
        for (std::size_t i = 0; i < regionRefs.size(); ++i) {
            const auto regMeshIds = fragment.meshRegions(static_cast<std::uint32_t>(regionRefs[i].chunk)).meshIds();
            if (regionRefs[i].slot >= regMeshIds.length())
                continue;
            auto it = meshPidToGlobalAtLod0.find(regMeshIds[regionRefs[i].slot]);
            if (it == meshPidToGlobalAtLod0.end()) {
                const auto chunk = meshChunks.find(regMeshIds[regionRefs[i].slot]);
                if (chunk != meshChunks.end() && chunk->second >= meshUnitIdSpan) {
                    unnumberedRegions.add(i);
                }
                continue;
            }
            if (it->second < numMeshes) {
                regionRefsByMeshGlobal[it->second].push_back(static_cast<std::uint32_t>(i));
            }
        }
        impl::reportUnresolvedMembers(report,
                                      "meshRegions",
                                      "regions",
                                      unnumberedRegions,
                                      "",
                                      Report::Code::ReferencesNameNoExportedObject);

        // Networks referencing each region via their Network ops' meshRegionIds,
        // walked in ascending net order.
        auto netsByRegion = impl::makeVec<pma::Vector<std::uint16_t>>(alloc);
        auto netsIndexOfRegion = impl::makeHashed<impl::PidIndexMap>(alloc);
        for (std::uint16_t n = 0; n < numNets; ++n) {
            const MLOpRec* rec = recOf(legacyNetworks.headOf(n).operation);
            if (rec == nullptr)
                continue;
            const auto opRegions = fragment.mlOperations(static_cast<std::uint32_t>(rec->chunk)).meshRegionIds();
            if (rec->slot >= opRegions.length())
                continue;
            const auto regs = opRegions[rec->slot];
            for (std::uint32_t k = 0; k < regs.length(); ++k) {
                auto regionIt = netsIndexOfRegion.find(regs[k]);
                if (regionIt == netsIndexOfRegion.end()) {
                    const std::uint32_t index = static_cast<std::uint32_t>(netsByRegion.size());
                    regionIt = netsIndexOfRegion.emplace(regs[k], index).first;
                    netsByRegion.emplace_back();
                }
                netsByRegion[regionIt->second].push_back(n);
            }
        }

        // Emit per-mesh region names + per-region network membership.
        for (std::uint16_t m = numMeshes; m-- > 0;) {
            const auto& refIdxs = regionRefsByMeshGlobal[m];
            for (std::uint16_t r = static_cast<std::uint16_t>(refIdxs.size()); r-- > 0;) {
                const MLRowRef& ref = regionRefs[refIdxs[r]];
                const auto regNames = fragment.meshRegions(static_cast<std::uint32_t>(ref.chunk)).names();
                const auto nm = entryAt(regNames, ref.slot, n2io::Buffer<const char>{});
                N2IO_IGNORE_USELESS_CAST_PUSH
                const auto s = impl::makeString(nm.data(), static_cast<std::size_t>(nm.length()), alloc);
                N2IO_IGNORE_USELESS_CAST_POP
                legacy.setMeshRegionName(m, r, s.c_str());
                const auto netIt = netsIndexOfRegion.find(ref.pid);
                if (netIt != netsIndexOfRegion.end() && !netsByRegion[netIt->second].empty()) {
                    const auto& nets = netsByRegion[netIt->second];
                    legacy.setNeuralNetworkIndicesForMeshRegion(m, r, nets.data(), static_cast<std::uint16_t>(nets.size()));
                }
            }
        }
    }

    // ML joints: the convention keys from the TransformScatter ops (one
    // rig-wide value, the gate having confirmed they agree) and one entry
    // per real TransformScatter row.
    {
        bool quaternionModule = false;
        mlJointsRotationFamily(fragment, quaternionModule);
        const auto rotType =
            quaternionModule ? dna::RotationRepresentation::Quaternion : dna::RotationRepresentation::EulerAngles;

        // The convention config is MANDATORY in the dna Ext format: emit the
        // FULL key set whenever the source carries ML data. Translation and
        // scale have one legacy type, the rotation type is the outputs'
        // representation; the other values are the stored state - a zero-init
        // coord/sign bundle mirrors a malformed source that omitted those
        // keys (or a rig without transform scatters).
        auto keys = impl::makeVec<std::uint16_t>(alloc);
        auto values = impl::makeVec<std::uint16_t>(alloc);
        {
            keys.push_back(static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointTranslationType));
            values.push_back(static_cast<std::uint16_t>(dna::TranslationRepresentation::Vector));
            keys.push_back(static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointRotationType));
            values.push_back(static_cast<std::uint16_t>(rotType));
            keys.push_back(static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointScaleType));
            values.push_back(static_cast<std::uint16_t>(dna::ScaleRepresentation::Vector));
            keys.push_back(static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointCoordinateSystemAxisX));
            values.push_back(static_cast<std::uint16_t>(conventionCoords.x));
            keys.push_back(static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointCoordinateSystemAxisY));
            values.push_back(static_cast<std::uint16_t>(conventionCoords.y));
            keys.push_back(static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointCoordinateSystemAxisZ));
            values.push_back(static_cast<std::uint16_t>(conventionCoords.z));
            keys.push_back(static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointRotationSignAxisX));
            values.push_back(rotationSignToLegacy(conventionSigns.x));
            keys.push_back(static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointRotationSignAxisY));
            values.push_back(rotationSignToLegacy(conventionSigns.y));
            keys.push_back(static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointRotationSignAxisZ));
            values.push_back(rotationSignToLegacy(conventionSigns.z));
            keys.push_back(static_cast<std::uint16_t>(dna::MachineLearnedBehaviorParameterKey::JointRotationSequence));
            values.push_back(static_cast<std::uint16_t>(conventionSequence));
        }
        ext.setMLJointsParameterKeys(keys.data(), static_cast<std::uint16_t>(keys.size()));
        ext.setMLJointsParameterValues(values.data(), static_cast<std::uint16_t>(values.size()));

        // DNA joint index = the recorded DNA enumeration order (ordinal
        // fallback); enumerating slot maps in LOD order would reshuffle.
        const auto jointPidToGlobal = pidToFormatIdx(jointOrderOf(fragment, Format::DNA, alloc), alloc);
        // A pairing of a joint the rig holds that the list does not number
        // leaves with its input; one naming no joint of the rig is not named.
        const auto heldJoints = objectChunks(fragment, dna3::objects::Joint, alloc);
        impl::DroppedIndices unnumberedPairings;

        // Entries group by group in emitted order: each position's first
        // row (by member, then row) in position order, then the
        // further rows at a position in that order - legacy lists a
        // scatter's outputs in sequence and an output's second pairing
        // after them. The control is the position's.
        const std::uint16_t numAttrs = numAttrsFromRotationType(static_cast<std::uint16_t>(rotType));
        auto inIndices = impl::makeVec<std::uint16_t>(alloc);
        auto outIndices = impl::makeVec<std::uint16_t>(alloc);
        bool decoded = true;
        for (const auto repPid : groupRepsBySet) {
            const auto g = groupOfRep(repPid);
            if (g == kNoGroup) {
                continue;
            }
            const auto& positions = groupPositions[g];
            const auto& members = groups[g].members;
            const auto& byPosition = groupRowsByPosition[g];
            const std::uint32_t width = static_cast<std::uint32_t>(positions.size());
            // A pairing the import stores in each chunk of a cover of its
            // LODs is one pairing: its rows at one position after the first
            // name the same (control, joint, attribute).
            const std::size_t groupStart = inIndices.size();
            const auto emitted = [&](std::uint16_t rtIdx, std::uint16_t outIndex) {
                for (std::size_t e = groupStart; e < inIndices.size(); ++e) {
                    if (inIndices[e] == rtIdx && outIndices[e] == outIndex) {
                        return true;
                    }
                }
                return false;
            };
            // Pass 0 takes the first TransformScatter row at each position,
            // pass 1 the rest.
            for (std::uint32_t pass = 0; pass < 2u && decoded; ++pass) {
                for (std::uint32_t k = 0; k < width && decoded; ++k) {
                    const MemberRow* first = byPosition.firstAt(k, members, dna3::MLOperationType::TransformScatter);
                    if (first == nullptr) {
                        continue;
                    }
                    const auto firstIndex = static_cast<std::uint32_t>(first - byPosition.rows.data());
                    const std::uint32_t bucketBegin = pass == 0u ? firstIndex : firstIndex + 1u;
                    const std::uint32_t bucketEnd = pass == 0u ? firstIndex + 1u : byPosition.rowStart[k + 1u];
                    if (bucketBegin >= bucketEnd) {
                        continue;
                    }
                    const std::uint16_t rtIdx = positions[k] != kNoControl
                                                    ? static_cast<std::uint16_t>(mlRangeStartRev + positions[k])
                                                    : rtIdxFromPid(twinControlAt(groups[g], byPosition, k));
                    if (rtIdx == static_cast<std::uint16_t>(0xFFFFu)) {
                        continue;
                    }
                    for (std::uint32_t r = bucketBegin; r < bucketEnd; ++r) {
                        const MemberRow ref = byPosition.rows[r];
                        const auto* member = members[ref.member];
                        if (member->type != dna3::MLOperationType::TransformScatter) {
                            continue;
                        }
                        const n2io::PersistentId joint = transformJointRow(member->pid)[ref.row];
                        const auto jIt = jointPidToGlobal.find(joint);
                        if (jIt == jointPidToGlobal.end()) {
                            if (heldJoints.find(joint) != heldJoints.end()) {
                                unnumberedPairings.add(inIndices.size() + unnumberedPairings.numIndices);
                            }
                            continue;
                        }
                        // The decode the gate judged every attribute by; a
                        // miss here is a defect in that pairing, and the
                        // caller discards the stream.
                        std::uint16_t slot = 0;
                        if (!mlJointsSlotOf(transformAttrRow(member->pid)[ref.row], quaternionModule, slot)) {
                            assert(false && "mlJointsAttributeGate admitted an attribute without a slot");
                            decoded = false;
                            break;
                        }
                        const std::uint32_t outIndex = static_cast<std::uint32_t>(jIt->second) * numAttrs + slot;
                        if (outIndex > kIndexListSpan) {
                            std::fprintf(stderr,
                                         "exportDNAStream: ML joints pairing of joint %u attribute slot %u "
                                         "has legacy output index %u, past the %u a 16-bit output index spans; the export "
                                         "refuses\n",
                                         static_cast<unsigned>(jIt->second),
                                         static_cast<unsigned>(slot),
                                         static_cast<unsigned>(outIndex),
                                         static_cast<unsigned>(kIndexListSpan));
                            return false;
                        }
                        if (pass == 1u && emitted(rtIdx, static_cast<std::uint16_t>(outIndex))) {
                            continue;
                        }
                        inIndices.push_back(rtIdx);
                        outIndices.push_back(static_cast<std::uint16_t>(outIndex));
                    }
                }
            }
        }
        if (!decoded) {
            return false;
        }
        impl::reportUnresolvedMembers(report,
                                      "mlJoints",
                                      "pairings",
                                      unnumberedPairings,
                                      " with their inputs",
                                      Report::Code::ReferencesNameNoExportedObject);
        ext.setMLJointsInputIndices(inIndices.data(), static_cast<std::uint16_t>(inIndices.size()));
        ext.setMLJointsOutputIndices(outIndices.data(), static_cast<std::uint16_t>(outIndices.size()));
    }

    // Ext layer emission: legacy-mirror = 1 ML type, 3 op sets sized numNets
    // with dep chain N->N->N; real Ext walks the derived sets.
    if (isExtMode) {
        // T is the graph's rank by id, S / O the derived-set positions;
        // deps map PIDs back to (S, O) pairs. Per-LOD activation comes from
        // the op rows.

        const auto controlActivity = controlActivityOver(fragment, numLODs, alloc);

        // MLP parameters: [netIdx] for an intermediate network; a network
        // whose output a scatter of the same graph consumes
        // (its dependencyOperationIds name the MLP op - the runtime's
        // getOperationOutputIndices) spells out
        // [netIdx, rows(layer0, lod0..), ..., rows(lastLayer, lod0..)]: the
        // runtime evaluates only the first rows[layer][L] rows of each layer at
        // LOD L. Non-final layers always run in full; the last layer's rows at
        // LOD L = one past the last of the NETWORK's outputs some consumer
        // needs at L, capped at the layer's numOutputs - output k is needed
        // where a consuming ControlScatter's k-th output control is active,
        // or a consuming TransformScatter op with a row reading k is active
        // (every consumer receives the whole output vector, so fan-out never
        // lengthens the rows). The runtime evaluates a prefix, so every
        // output before the last needed one is computed too.
        // Scatter consumers per dependency PID, read once over every graph
        // (folded group members included: each carries its own rows); a
        // dependency the file does not list never feeds a row count.
        auto scatterOps = impl::makeVec<const MLOpRec*>(alloc);
        auto scatterConsumers = impl::makeVec<pma::Vector<std::uint32_t>>(alloc);  // `scatterOps` indices per dependency
        auto scatterConsumersIndexOf = impl::makeHashed<impl::PidIndexMap>(alloc);
        for (std::size_t T = 0; T < graphOps.size(); ++T) {
            for (const auto& scatterOp : graphOps[T]) {
                if (!isScatterKind(scatterOp.type)) {
                    continue;
                }
                const auto depRow = depRowOf(scatterOp);
                for (std::uint32_t k = 0; k < depRow.length(); ++k) {
                    if (listedDependencyOf(T, depRow[k]) == kNotListed) {
                        continue;
                    }
                    auto consumersIt = scatterConsumersIndexOf.find(depRow[k]);
                    if (consumersIt == scatterConsumersIndexOf.end()) {
                        const n2io::PersistentId dependency = depRow[k];
                        const std::uint32_t index = static_cast<std::uint32_t>(scatterConsumers.size());
                        consumersIt = scatterConsumersIndexOf.emplace(dependency, index).first;
                        scatterConsumers.emplace_back();
                    }
                    scatterConsumers[consumersIt->second].push_back(static_cast<std::uint32_t>(scatterOps.size()));
                    scatterOps.push_back(&scatterOp);
                }
            }
        }
        auto appendMLPRowParameters = [&](const MLOpRec& mlpOp, std::uint16_t netIdx, pma::Vector<std::uint32_t>& params) {
            // Per LOD: one past the last output a consumer needs there.
            pma::Vector<std::uint32_t> rowsAt(numLODs, std::uint32_t{0}, alloc);
            bool anyConsumer = false;
            const auto consumersIt = scatterConsumersIndexOf.find(mlpOp.pid);
            const std::size_t numConsumers =
                consumersIt == scatterConsumersIndexOf.end() ? 0u : scatterConsumers[consumersIt->second].size();
            for (std::size_t c = 0; c < numConsumers; ++c) {
                const MLOpRec& scatterOp = *scatterOps[scatterConsumers[consumersIt->second][c]];
                if (scatterOp.type == dna3::MLOperationType::TransformScatter) {
                    if (transformRowByOp.find(scatterOp.pid) == nullptr) {
                        continue;
                    }
                    const auto sources = transformSourceRow(scatterOp.pid);
                    const auto rows = memberRowLength(scatterOp);
                    anyConsumer = true;
                    std::uint32_t needed = 0;
                    for (n2io::LengthType i = 0; i < rows; ++i) {
                        needed = std::max(needed, sources[i] + 1u);
                    }
                    for (const auto L : scatterOp.activeLods) {
                        if (L < numLODs) {
                            rowsAt[L] = std::max(rowsAt[L], needed);
                        }
                    }
                    continue;
                }
                if (scatterRowByOp.find(scatterOp.pid) == nullptr)
                    continue;
                const auto row = controlScatterRow(scatterOp.pid);
                const auto sources = controlScatterSourceRow(scatterOp.pid);
                const auto rows = std::min(row.length(), sources.length());
                anyConsumer = true;
                // A row counts where the scatter op runs AND its control is
                // active, as the import's residency check reads it.
                for (n2io::LengthType i = 0; i < rows; ++i) {
                    const auto* controlLods = controlActivity.find(row[i]);
                    if (controlLods == nullptr) {
                        continue;
                    }
                    for (const auto L : scatterOp.activeLods) {
                        if (L < numLODs && std::binary_search(controlLods->begin(), controlLods->end(), L)) {
                            rowsAt[L] = std::max(rowsAt[L], sources[i] + 1u);
                        }
                    }
                }
            }
            if (!anyConsumer)
                return;
            const n2io::LengthType numLayers = legacyNetworks.numLayers(netIdx);
            for (n2io::LengthType l = 0; l < numLayers; ++l) {
                const std::uint32_t full = legacyNetworks.width(netIdx, l);
                for (const auto rowsAtLod : fromFinestLOD(rowsAt, finestLOD)) {
                    params.push_back(l + 1u < numLayers ? full : std::min(full, rowsAtLod));
                }
            }
        };

        // Per-LOD active op indices per (T, S), in op-rank order; a group
        // is active where any member is.
        auto perTSLodOps = impl::makeVec<pma::Vector<pma::Vector<pma::Vector<std::uint16_t>>>>(alloc);
        perTSLodOps.resize(setRankByT.size());
        for (std::size_t T = 0; T < setRankByT.size(); ++T) {
            perTSLodOps[T].resize(setRankByT[T].size());
            for (std::size_t S = 0; S < setRankByT[T].size(); ++S)
                perTSLodOps[T][S].assign(numLODs, {});
        }
        for (std::size_t T = 0; T < setRankByT.size(); ++T) {
            for (std::size_t S = 0; S < setRankByT[T].size(); ++S) {
                for (std::size_t O = 0; O < opsByTS[T][S].size(); ++O) {
                    const auto g = groupOfRep(opsByTS[T][S][O].pid);
                    const auto& active = g != kNoGroup ? groups[g].groupActive : opsByTS[T][S][O].activeLods;
                    for (std::size_t k = 0; k < active.size(); ++k)
                        perTSLodOps[T][S][active[k]].push_back(static_cast<std::uint16_t>(O));
                }
            }
        }

        for (std::uint16_t T = static_cast<std::uint16_t>(setRankByT.size()); T-- > 0;) {
            for (std::uint16_t S = static_cast<std::uint16_t>(setRankByT[T].size()); S-- > 0;) {
                emitLODIndicesWithDedup(
                    perTSLodOps[T][S],
                    finestLOD,
                    [&](std::uint16_t idx, const std::uint16_t* data, std::uint16_t numIndices) {
                        ext.setMLOperationIndices(T, S, idx, data, numIndices);
                    },
                    [&](std::uint16_t lod, std::uint16_t idx) { ext.setLODMLOperationMapping(T, S, lod, idx); });

                const auto setType = kTypeByRank[setRankByT[T][S]];
                for (std::uint16_t O = static_cast<std::uint16_t>(opsByTS[T][S].size()); O-- > 0;) {
                    const auto& rec = opsByTS[T][S][O];

                    // An ext MLP op's first parameter is its network index, so a
                    // Network op without a configuration row is emitted
                    // Unspecified rather than as an MLP without one.
                    dna::MachineLearnedBehaviorOperationType extOpType = mlOperationTypeToExt(setType);
                    auto params = impl::makeVec<std::uint32_t>(alloc);
                    // Dependencies: op PIDs back to (set position, op position) pairs.
                    const auto depRow = depRowOf(rec);
                    auto depSetIndicesV = impl::makeVec<std::uint16_t>(alloc);
                    auto depOpIndicesV = impl::makeVec<std::uint16_t>(alloc);
                    for (std::uint32_t k = 0; k < depRow.length(); ++k) {
                        const std::uint32_t at = listedDependencyOf(T, depRow[k]);
                        if (at == kNotListed)
                            continue;
                        depSetIndicesV.push_back(recTSOs[at].S);
                        depOpIndicesV.push_back(recTSOs[at].O);
                    }
                    switch (rec.type) {
                    case dna3::MLOperationType::Gather: {
                        const GatherInputs& inputs = gatherInputsOf(rec.pid);
                        params.assign(inputs.indices.begin(), inputs.indices.end());
                        noteGatherInputsLeftOut(rec.pid, inputs);
                        break;
                    }
                    case dna3::MLOperationType::ControlScatter:
                    case dna3::MLOperationType::TransformScatter: {
                        auto outputs = impl::makeVec<std::uint16_t>(alloc);
                        if (!scatterOutputIndices(rec.pid, outputs)) {
                            return false;
                        }
                        params.reserve(outputs.size());
                        for (const auto rt : outputs) {
                            params.push_back(rt);
                        }
                        break;
                    }
                    case dna3::MLOperationType::Network: {
                        const std::size_t net = legacyNetworks.networkOf(rec.pid);
                        if (net == numNets) {
                            extOpType = dna::MachineLearnedBehaviorOperationType::Unspecified;
                            break;
                        }
                        const std::uint16_t netIdx = static_cast<std::uint16_t>(net);
                        params.push_back(netIdx);
                        appendMLPRowParameters(rec, netIdx, params);
                        break;
                    }
                    case dna3::MLOperationType::WeightedSum: {
                        // params[0] is the op's output width - its first listed
                        // dependency's produced width less the rows the file
                        // does not hold, 0 under a recorded loss when none is
                        // derivable - then each weight whose dependency the file
                        // lists, and those past the dependencies as stored: a
                        // term the file does not list adds nothing and leaves
                        // with its weight.
                        const auto* at = wsumRowByOp.find(rec.pid);
                        if (at != nullptr) {
                            std::uint32_t width = 0;
                            const auto* const leftOut = leftOutRowsOf(rec.pid);
                            if (producedWidthOf(rec.pid, width)) {
                                width -= leftOut == nullptr ? 0u : static_cast<std::uint32_t>(leftOut->size());
                            } else {
                                char note[192];
                                std::snprintf(note,
                                              sizeof(note),
                                              "machineLearnedBehavior/WeightedSum operation %u: no dependency produces "
                                              "a width; the output count exports as 0",
                                              static_cast<unsigned>(rec.pid.ordinal()));
                                addNote(report, Report::Code::MLWeightedSumWithoutWidth, note);
                                width = 0;
                            }
                            params.push_back(width);
                            const auto row = fragment.mlWeightedSums(at->chunk).weightedSums()[at->slot].weights();
                            const bool everyDependencyListed = depOpIndicesV.size() == depRow.length();
                            for (std::uint32_t k = 0; k < row.length(); ++k) {
                                if (!everyDependencyListed && k < depRow.length() &&
                                    listedDependencyOf(T, depRow[k]) == kNotListed) {
                                    continue;
                                }
                                std::uint32_t bits;
                                const float f = row[k];
                                std::memcpy(&bits, &f, sizeof(float));
                                params.push_back(bits);
                            }
                        }
                        break;
                    }
                    case dna3::MLOperationType::Invalid:
                    default:
                        break;
                    }
                    ext.setMLOperationType(T, S, O, extOpType);
                    ext.setMLOperationParameters(T, S, O, params.data(), static_cast<std::uint16_t>(params.size()));
                    if (!depSetIndicesV.empty()) {
                        ext.setMLOperationDependencyOperationSetIndices(T,
                                                                        S,
                                                                        O,
                                                                        depSetIndicesV.data(),
                                                                        static_cast<std::uint16_t>(depSetIndicesV.size()));
                        ext.setMLOperationDependencyOperationIndices(T,
                                                                     S,
                                                                     O,
                                                                     depOpIndicesV.data(),
                                                                     static_cast<std::uint16_t>(depOpIndicesV.size()));
                    }
                }
            }
        }
    } else {
        // Emit per-LOD index lists for each of the 3 mirror sets, with dedup
        // (reusing the activation-derived per-LOD net lists).
        for (std::uint16_t s = 0; s < 3u; ++s) {
            const std::uint16_t typeIdx = 0u;
            const std::uint16_t opSetIdx = s;
            emitLODIndicesWithDedup(
                legacyPerLodNets,
                finestLOD,
                [&](std::uint16_t idx, const std::uint16_t* data, std::uint16_t numIndices) {
                    ext.setMLOperationIndices(typeIdx, opSetIdx, idx, data, numIndices);
                },
                [&](std::uint16_t lod, std::uint16_t idx) { ext.setLODMLOperationMapping(typeIdx, opSetIdx, lod, idx); });
        }
        // Emit per-op type + parameters + dependency edges for each of the
        // 3 op sets.
        for (std::uint16_t n = numNets; n-- > 0;) {
            // Gather op: params = the inputs the net's Gather lists.
            ext.setMLOperationType(0u, 0u, n, dna::MachineLearnedBehaviorOperationType::Gather);
            const auto& inputIndices = gatherInputsOf(gatherOpsById[n]).indices;
            pma::Vector<std::uint32_t> gParams(inputIndices.size(), std::uint32_t{}, alloc);
            for (std::size_t k = 0; k < inputIndices.size(); ++k)
                gParams[k] = inputIndices[k];
            ext.setMLOperationParameters(0u, 0u, n, gParams.data(), static_cast<std::uint16_t>(gParams.size()));

            // MLP op: params = [networkIdx], depends on Gather[n].
            ext.setMLOperationType(0u, 1u, n, dna::MachineLearnedBehaviorOperationType::MLP);
            std::uint32_t mlpParam = n;
            ext.setMLOperationParameters(0u, 1u, n, &mlpParam, 1u);
            std::uint16_t depSet = 0u, depOp = n;
            ext.setMLOperationDependencyOperationSetIndices(0u, 1u, n, &depSet, 1u);
            ext.setMLOperationDependencyOperationIndices(0u, 1u, n, &depOp, 1u);

            // Scatter op: params = the net's output indices.
            ext.setMLOperationType(0u, 2u, n, dna::MachineLearnedBehaviorOperationType::Scatter);
            pma::Vector<std::uint32_t> sParams(netOutputIndices[n].size(), std::uint32_t{}, alloc);
            for (std::size_t k = 0; k < netOutputIndices[n].size(); ++k)
                sParams[k] = netOutputIndices[n][k];
            ext.setMLOperationParameters(0u, 2u, n, sParams.data(), static_cast<std::uint16_t>(sParams.size()));
            depSet = 1u;
            depOp = n;
            ext.setMLOperationDependencyOperationSetIndices(0u, 2u, n, &depSet, 1u);
            ext.setMLOperationDependencyOperationIndices(0u, 2u, n, &depOp, 1u);
        }
    }
    return true;
    N2IO_IGNORE_USELESS_CAST_POP
}

bool dna3MLBehaviorToDNA(const dna3::Fragment& fragment,
                         dna::MachineLearnedBehaviorWriter& legacy,
                         dna::MachineLearnedBehaviorExtWriter& ext,
                         std::uint16_t numLODs,
                         std::uint16_t finestLOD,
                         std::uint16_t numMeshes,
                         Report& report,
                         DNALayersWritten& written,
                         const pma::PolyAllocator<char>& alloc) {
    return mlBehaviorToDNA(fragment, &legacy, &ext, numLODs, finestLOD, numMeshes, report, written, nullptr, alloc);
}

bool dnaMLControlNamesToDNA3(const dna::MachineLearnedBehaviorReader& reader,
                             dna3::Fragment& fragment,
                             Report& report,
                             const pma::PolyAllocator<char>& alloc) {
    const dna3::Fragment& cfrag = fragment;
    PidVec order{alloc};
    tryReadFormatOrder(cfrag, Format::DNA, dna3::objects::MLControl, order);
    const std::size_t slots = std::min<std::size_t>(order.size(), reader.getMLControlCount());
    bool fused = false;
    for (std::size_t i = 0; i < slots && !fused; ++i) {
        fused = order[i] == n2io::PersistentId{};
    }
    if (!fused) {
        return true;
    }
    const auto record = [&fragment](av::ConstArrayView<av::ConstArrayView<char>> names) {
        if (recordFormatOrderNames(fragment, Format::DNA, dna3::objects::MLControl, names)) {
            return true;
        }
        std::fprintf(stderr,
                     "dnaMLControlNamesToDNA3: recording the fused ML controls' legacy names refused; the import refuses\n");
        return false;
    };
    // The export answers a recorded name back: the entry's names go first,
    // so every fused slot is held against the derivation.
    if (!record(av::ConstArrayView<av::ConstArrayView<char>>{})) {
        return false;
    }
    auto derived = impl::makeVec<impl::String>(alloc);
    Report notes{alloc.getMemoryResource()};
    DNALayersWritten written;
    if (!mlBehaviorToDNA(cfrag, nullptr, nullptr, resolveNumLODs(cfrag), 0u, 0u, notes, written, &derived, alloc)) {
        addNote(report,
                Report::Code::MLLayerRefusedByDNAExport,
                "machineLearnedBehavior/ML control names: the DNA export refuses the ML layer as imported; every fused ML "
                "control keeps its legacy name");
        derived.clear();
    }
    auto names = impl::makeVec<av::ConstArrayView<char>>(alloc);
    names.resize(slots);
    std::size_t unnamed = 0u;
    std::size_t firstUnnamed = 0u;
    for (std::size_t i = 0; i < slots; ++i) {
        const auto name = reader.getMLControlName(static_cast<std::uint16_t>(i));
        const bool same = i < derived.size() && derived[i].size() == name.size() &&
                          (name.size() == 0u || std::memcmp(derived[i].data(), name.data(), name.size()) == 0);
        if (order[i] == n2io::PersistentId{} && !same) {
            names[i] = av::ConstArrayView<char>{name.data(), name.size()};
            if (name.size() == 0u && unnamed++ == 0u) {
                firstUnnamed = i;
            }
        }
    }
    if (!record(av::ConstArrayView<av::ConstArrayView<char>>{names.data(), names.size()})) {
        return false;
    }
    // A slot's empty name cell is a slot with no name recorded: the empty
    // name itself is what the fragment cannot hold.
    if (unnamed != 0u) {
        char note[256];
        std::snprintf(note,
                      sizeof(note),
                      "machineLearnedBehavior/ML control names: %u fused ML controls are named with the empty string, the "
                      "first ML control %u; a slot records no empty name, so a DNA export names each as it derives",
                      static_cast<unsigned>(unnamed),
                      static_cast<unsigned>(firstUnnamed));
        addNote(report, Report::Code::MLControlsNamedEmpty, note);
    }
    return true;
}

}  // namespace dna3tools
