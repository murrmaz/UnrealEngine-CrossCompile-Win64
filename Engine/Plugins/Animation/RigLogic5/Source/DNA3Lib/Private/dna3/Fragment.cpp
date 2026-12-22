// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "dna3/Backing.h"
#include "dna3/FragmentImpl.h"
#include "dna3/Introspect.h"
#include "dna3/IntrospectImpl.h"
#include "dna3/SaveImpl.h"
#include "dna3/Schema.h"
#include "dna3/SchemaInstantiations.h"
#include "dna3/SchemaTypeList.h"
#include "dna3/TypeDefs.h"
#include "dna3/Types.h"
#include "dna3/ValidationImpl.h"
#include "dna3/ViewAccess.h"
#include "dna3/views/Descriptor.h"

#include <n2io/Buffer.h>
#include <n2io/ByteOrderSwap.h>
#include <n2io/Checkpoint.h>
#include <n2io/Columns.h>
#include <n2io/Compact.h>
#include <n2io/Convert.h>
#include <n2io/Flags.h>
#include <n2io/Hash.h>
#include <n2io/Image.h>
#include <n2io/ImageImpl.h>
#include <n2io/Macros.h>
#include <n2io/ReadOnlyImage.h>
#include <n2io/ReadWriteImage.h>
#include <n2io/Remap.h>
#include <n2io/Schema.h>
#include <n2io/SchemaWalk.h>
#include <n2io/StreamTraits.h>
#include <n2io/Streaming.h>
#include <n2io/StreamingImage.h>
#include <n2io/Types.h>
#include <n2io/UnitMetadata.h>
#include <n2io/Utils.h>
#include <n2io/Validation.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <type_traits>
#include <utility>

namespace dna3 {
namespace format {

using ReadWriteImage = n2io::ReadWriteImage<DNASchema, ImageAllocator>;
using ReadOnlyImage = n2io::ReadOnlyImage<DNASchema>;
using StreamingImage = n2io::StreamingImage<DNASchema, ImageAllocator>;

}  // namespace format

namespace {

// Registered on every mutable image; Buffer<PersistentId> calls it once per
// assigned id during resize-grow. Metadata bytes can shift between calls
// (cascade), so the counter is re-located through the IndexTable each time.
std::uint32_t nextOrdinal(n2io::ResidentImage* image, n2io::ObjectType ot) {
    auto* metadataIdx = indexOf<format::FragmentMetadataUnit>(image, 0);
    if (metadataIdx == nullptr) {
        return n2io::kInvalidOrdinal;
    }
    const auto counterArrayOffset =
        metadataIdx->offset(image->get(0)) + offsetof(format::FragmentMetadataUnit, nextOrdinalByObjectType);
    auto* arr = reinterpret_cast<n2io::Array<std::uint32_t>*>(image->get(counterArrayOffset));
    if (ot.value >= arr->length()) {
        return n2io::kInvalidOrdinal;
    }
    auto& cell = arr->data()[ot.value];
    if (cell > n2io::kMaxOrdinal) {
        return n2io::kInvalidOrdinal;
    }
    // Direct byte mutation bypasses Buffer/Proxy dirty-marking.
    image->dirty(counterArrayOffset);
    return cell++;
}

bool hasNextOrdinals(n2io::ResidentImage* image, n2io::ObjectType ot, std::uint32_t numOrdinals) {
    auto* metadataIdx = indexOf<format::FragmentMetadataUnit>(image, 0);
    if (metadataIdx == nullptr) {
        return false;
    }
    const auto counterArrayOffset =
        metadataIdx->offset(image->get(0)) + offsetof(format::FragmentMetadataUnit, nextOrdinalByObjectType);
    const auto* cimage = image;
    const auto* arr = reinterpret_cast<const n2io::Array<std::uint32_t>*>(cimage->get(counterArrayOffset));
    if (ot.value >= arr->length()) {
        return false;
    }
    const auto cell = arr->data()[ot.value];
    if (cell > n2io::kMaxOrdinal) {
        return false;
    }
    const auto remaining = n2io::kMaxOrdinal + 1u - cell;
    return numOrdinals <= remaining;
}

// A zero-copy load shares one multi-partition buffer across sibling
// Fragments; the whole-backing save fast paths are sound only without such
// foreign entries, or a raw byte write would ship sibling partitions -
// including ones the aggregator already detached.
bool hasForeignEntries(const n2io::ResidentImage* image) {
    const auto* imageImpl = static_cast<const n2io::ImageImpl*>(image);
    const auto aid = imageImpl->assetId();
    const auto fid = imageImpl->fragmentId();
    const auto* indexTable = n2io::indexTableOf(static_cast<const n2io::Image*>(image));
    if (indexTable == nullptr) {
        return false;
    }
    for (const auto& idx : *indexTable) {
        if (idx.assetId != aid || idx.fragmentId != fid) {
            return true;
        }
    }
    return false;
}

bool hasIndexFlags(const n2io::ResidentImage* image, n2io::FlagsType mask) {
    const auto* indexTable = n2io::indexTableOf(static_cast<const n2io::Image*>(image));
    if (indexTable == nullptr) {
        return false;
    }
    const n2io::LengthType length = indexTable->indices.length();
    for (n2io::LengthType slot = 0; slot < length; ++slot) {
        if ((image->flags(slot) & mask) != 0u) {
            return true;
        }
    }
    return false;
}

// Bytes outside the packed layout a load or clean leaves: entries at the
// aligned manifest prefix, units contiguous in table order from the
// entries' aligned end to the image's end. A zero-copy view can hold a
// tail or a gap with every hash valid and no flag set.
bool hasSlack(const n2io::ResidentImage* image) {
    const auto* indexTable = n2io::indexTableOf(static_cast<const n2io::Image*>(image));
    if (indexTable == nullptr) {
        return false;
    }
    const n2io::AbsOffType indicesStart = sizeof(n2io::ImageHeader) + offsetof(n2io::IndexTable, indices) +
                                          static_cast<n2io::AbsOffType>(indexTable->indices.offset());
    n2io::AbsOffType cursor = n2io::impl::kManifestPrefixSize;
    if (indicesStart != cursor) {
        return true;
    }
    cursor += n2io::aligned<n2io::AbsOffType>(indexTable->indices.length() * sizeof(n2io::Index), N2IO_DEFAULT_ALIGNMENT);
    const char* base = image->get(0);
    for (const auto& idx : *indexTable) {
        if (idx.offset(base) != cursor) {
            return true;
        }
        cursor += idx.size;
    }
    return cursor != image->size();
}

Result writeLiveBytes(const n2io::ResidentImage* image, BoundedIOStream* stream) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    const auto imageSize = static_cast<std::size_t>(image->size());
    N2IO_IGNORE_USELESS_CAST_POP
    if (!n2io::StreamTraits<BoundedIOStream>::write(*stream, image->get(0), imageSize)) {
        return Result{Status::SaveFailed, 0u};
    }
    return Result{Status::Ok, image->size()};
}

// Number of partitions, one per identity record; the first one's identity
// is written to the out-params.
n2io::SizeType countPartitions(const format::DNASchema* view, n2io::AssetId& outAssetId, n2io::FragmentId& outFragmentId) {
    n2io::SizeType found = 0;
    forEachIdentityRecord(view->indexTable, [&](const n2io::Index& record) -> bool {
        if (found == 0u) {
            outAssetId = record.assetId;
            outFragmentId = record.fragmentId;
        }
        ++found;
        return true;
    });
    return found;
}

// A 64-bit stream extent the host can address: validated before any
// narrowing to the scratch's size_t.
bool addressable(n2io::SizeType bytes, const pma::Vector<char, format::ImageAllocator>& scratch) {
    return bytes <= scratch.max_size();
}

bool overlap(av::ConstArrayView<char> a, av::ConstArrayView<char> b) {
    const std::less<const char*> precedes{};
    return precedes(a.data(), b.data() + b.size()) && precedes(b.data(), a.data() + a.size());
}

// The manifest's block is the image's offsets ahead of its units, which its
// extent counts resident or not.
bool reachesBlocksOf(const n2io::ResidentImage* streaming, av::ConstArrayView<char> bytes) {
    const char* base = streaming->get(0);
    const auto& indices = n2io::indexTableOf(base)->indices;
    n2io::SizeType unitSizes = 0u;
    N2IO_IGNORE_USELESS_CAST_PUSH
    for (n2io::LengthType i = 0u; i < indices.length(); ++i) {
        const n2io::Index& idx = indices[i];
        unitSizes += idx.size;
        if (streaming->status(i) != n2io::UnitStatus::Ready) {
            continue;
        }
        if (overlap(bytes, {streaming->get(idx.offset(base)), static_cast<std::size_t>(idx.size)})) {
            return true;
        }
    }
    return overlap(bytes, {base, static_cast<std::size_t>(streaming->size() - unitSizes)});
    N2IO_IGNORE_USELESS_CAST_POP
}

}  // namespace

template<class TStream>
ScopedPtr<Fragment, FactoryDestroy<Fragment>> Fragment::Impl::requiredOf(n2io::DatabaseId databaseId,
                                                                         n2io::AssetId assetId,
                                                                         n2io::FragmentId fragmentId,
                                                                         TStream* stream,
                                                                         MemoryResource* memRes_) {
    auto stated = makeScoped<Fragment>(memRes_);
    PolyAllocator<format::ReadWriteImage> imageAlloc{memRes_};
    format::ReadWriteImage* required = imageAlloc.newObject(databaseId, assetId, fragmentId, memRes_);
    stated->pImpl->install(makeScopedImage(required, memRes_));
    const auto requiredTypes = filters::presets::required();
    filters::FragmentFilter requiredUnits{assetId, fragmentId, &requiredTypes};
    if (!n2io::StreamTraits<TStream>::seek(*stream, 0u) || !required->load(stream, &requiredUnits)) {
        stated.reset();
    }
    return stated;
}

template<class TStream>
Result Fragment::Impl::reload(n2io::DatabaseId databaseId,
                              n2io::AssetId assetId,
                              n2io::FragmentId fragmentId,
                              TStream* stream,
                              const ChangedPartitions& changed,
                              const n2io::ImageFilter* filter,
                              const Fragment* owner,
                              Checkpoint& checkpoint) {
    // The caller's Mutable gate makes this downcast safe: ReadWriteImage is
    // the only Mutable image kind.
    auto* loaded = static_cast<format::ReadWriteImage*>(pImage.get());
    checkpoint.capture(loaded);
    const auto stated = filter != nullptr ? requiredOf(databaseId, assetId, fragmentId, stream, memRes)
                                          : ScopedPtr<Fragment, FactoryDestroy<Fragment>>{};
    if (filter != nullptr && !stated) {
        checkpoint.restore(loaded);
        return Result{Status::LoadFailed, 0};
    }
    // The n2io load gates the header's databaseId against the cached one
    // and keys the partition on the cached (assetId, fragmentId), so the
    // adoption is stamped ahead of it.
    loaded->setDatabaseId(databaseId);
    loaded->setAssetId(assetId);
    loaded->setFragmentId(fragmentId);
    const filters::FragmentFilter partFilter{assetId, fragmentId, filter};
    const n2io::ResidentImage* changedImage = changed.holds(assetId, fragmentId) ? loaded : nullptr;
    impl::FragmentScope asked = stated ? impl::FragmentScope{*stated, &partFilter, owner, changedImage}
                                       : impl::FragmentScope{impl::FragmentContext::Sets::Held, &partFilter, changedImage};
    if (!n2io::StreamTraits<TStream>::seek(*stream, 0u) || !loaded->load(stream, &asked)) {
        checkpoint.restore(loaded);
        return Result{Status::LoadFailed, 0};
    }
    if (asked.unanswered()) {
        checkpoint.restore(loaded);
        return Result{Status::UnitNotResident, 0u};
    }
    loaded->setNextOrdinalFn(&nextOrdinal);
    loaded->setHasNextOrdinalsFn(&hasNextOrdinals);
    const auto validated = validateOrdinalCounters();
    if (!validated) {
        checkpoint.restore(loaded);
        return validated;
    }
    return loadVerdict(n2io::viewAs<const n2io::ImageHeader>(static_cast<const n2io::ResidentImage*>(loaded)->get(0))->version,
                       loaded->size());
}

n2io::ResidentImage* Fragment::Impl::image() {
    if (!pImage) {
        create(n2io::DatabaseId{0u}, n2io::AssetId{0u}, n2io::FragmentId{0u});
    }
    return pImage.get();
}

bool Fragment::Impl::replaceable() const {
    if (!pImage) {
        return true;
    }
    struct Scan : n2io::Enumerator {
        const n2io::ResidentImage* image;
        bool requiredAtRest = true;
        explicit Scan(const n2io::ResidentImage* image_) :
            image{image_} {
        }
        bool visit(n2io::Unit u) override {
            requiredAtRest =
                n2io::isRequiredUnit<format::DNASchema>(u.type()) && u.status() != n2io::UnitStatus::Pending && !edited(u);
            return requiredAtRest;
        }
        // The metadata unit holds the ordinal counters alone: its Dirty
        // marks construction, an assignment or a remap, never an edit of
        // its own. Only a Mutable backing takes an edit; Dirty a
        // file carries on another backing is its stale hash.
        bool edited(const n2io::Unit& u) const {
            return u.type() != format::FragmentMetadataUnit::type() && (u.flags() & n2io::flags::Dirty) != 0u &&
                   (image->traits() & n2io::traits::Mutable) != 0u;
        }
    } scan{pImage.get()};
    pImage->enumerate(&scan);
    return scan.requiredAtRest;
}

bool Fragment::Impl::aliases(const char* bytes, std::size_t size) const {
    if (!pImage) {
        return false;
    }
    const n2io::ResidentImage* backing = pImage.get();
    const av::ConstArrayView<char> handed{bytes, size};
    const auto traits = backing->traits();
    if ((traits & n2io::traits::Reloadable) != 0u) {
        return reachesBlocksOf(backing, handed);
    }
    if ((traits & n2io::traits::Mutable) == 0u) {
        return false;
    }
    N2IO_IGNORE_USELESS_CAST_PUSH
    return overlap(handed, {backing->get(0), static_cast<std::size_t>(backing->size())});
    N2IO_IGNORE_USELESS_CAST_POP
}

namespace {

class AnyDispatch final : public n2io::SchemaDispatchSink {
public:
    bool visit(n2io::SchemaDispatch*) override {
        any = true;
        return false;
    }

    bool any = false;
};

// Moves the visited dispatcher from one image to another; enumeration
// reads ahead, so the move is safe mid-walk and keeps the order.
class CarryChain final : public n2io::SchemaDispatchSink {
public:
    CarryChain(n2io::ResidentImage* from_, n2io::ResidentImage* to_) :
        from{from_},
        to{to_} {
        assert(from != to && "a chain carried onto its own image");
    }

    bool visit(n2io::SchemaDispatch* dispatch) override {
        from->uninstallSchemaDispatch(dispatch);
        to->installSchemaDispatch(dispatch);
        return true;
    }

    n2io::ResidentImage* from;
    n2io::ResidentImage* to;
};

}  // namespace

Fragment::Impl::~Impl() {
    if (pImage) {
        for (std::size_t i = 0; i < attached.size(); ++i) {
            assert(attached[i].wrappers == 0u && "a fragment destroyed under an attached extension wrapper");
            pImage->uninstallSchemaDispatch(attached[i].dispatch.get());
        }
    }
    attached.clear();
    assert(!hasExtensions() && "a fragment destroyed under an attached extension wrapper");
}

bool Fragment::Impl::hasExtensions() const {
    if (!pImage) {
        return false;
    }
    AnyDispatch any;
    pImage->enumerateSchemaDispatches(&any);
    return any.any;
}

bool Fragment::Impl::ownsExtensions() const {
    if (!pImage) {
        return true;
    }
    const auto owned = driveExtensions(pImage.get(), [this](ext::ExtensionDispatch& extension) {
        for (const auto& own : attached) {
            if (own.dispatch.get() == &extension && own.wrappers == 0u) {
                return Result{Status::Ok, 0u};
            }
        }
        return Result{Status::LoadFailed, 0u};
    });
    return static_cast<bool>(owned);
}

void Fragment::Impl::install(ScopedImagePtr image_) {
    if (pImage) {
        CarryChain carry{pImage.get(), image_.get()};
        pImage->enumerateSchemaDispatches(&carry);
    }
    pImage = std::move(image_);
}

bool Fragment::Impl::create(n2io::DatabaseId databaseId, n2io::AssetId assetId, n2io::FragmentId fragmentId) {
    PolyAllocator<format::ReadWriteImage> imageAlloc{memRes};
    format::ReadWriteImage* authored = imageAlloc.newObject(databaseId, assetId, fragmentId, memRes);
    install(makeScopedImage(authored, memRes));
    authorEmpty();
    return true;
}

void Fragment::Impl::authorEmpty() {
    auto* authored = static_cast<format::ReadWriteImage*>(pImage.get());
    authored->init();
    auto* header = n2io::viewAs<n2io::ImageHeader>(authored->get(0));
    header->databaseId = authored->databaseId();
    authored->setNextOrdinalFn(&nextOrdinal);
    authored->setHasNextOrdinalsFn(&hasNextOrdinals);

    // Pre-size the full ordinal counter array while the metadata unit is
    // the only one, so it never grows later. bufferOf bootstraps
    // FragmentMetadataUnit on first miss via onUnitsMissing.
    auto counters = n2io::bufferOf<
        std::uint32_t,
        n2io::MemberOf<format::FragmentMetadataUnit, offsetof(format::FragmentMetadataUnit, nextOrdinalByObjectType)>>(
        authored,
        0,
        n2io::traits::Mutable);
    counters.resize(format::FragmentMetadataUnit::kNextOrdinalCells);
}

bool Fragment::Impl::load(n2io::DatabaseId databaseId,
                          n2io::AssetId assetId,
                          n2io::FragmentId fragmentId,
                          const char* buffer,
                          std::size_t size) {
    PolyAllocator<format::ReadOnlyImage> imageAlloc{memRes};
    format::ReadOnlyImage* loaded = imageAlloc.newObject(databaseId, assetId, fragmentId, buffer, size);
    install(makeScopedImage(loaded, memRes));
    return true;
}

Status Fragment::Impl::load(n2io::DatabaseId databaseId,
                            n2io::AssetId assetId,
                            n2io::FragmentId fragmentId,
                            BoundedIOStream* stream,
                            const ChangedPartitions& changed,
                            const n2io::ImageFilter* filter) {
    const auto stated = filter != nullptr ? requiredOf(databaseId, assetId, fragmentId, stream, memRes)
                                          : ScopedPtr<Fragment, FactoryDestroy<Fragment>>{};
    if (filter != nullptr && !stated) {
        return Status::LoadFailed;
    }
    PolyAllocator<format::ReadWriteImage> imageAlloc{memRes};
    format::ReadWriteImage* loaded = imageAlloc.newObject(databaseId, assetId, fragmentId, memRes);

    const filters::FragmentFilter partFilter{assetId, fragmentId, filter};
    const n2io::ResidentImage* changedImage = changed.holds(assetId, fragmentId) ? loaded : nullptr;
    impl::FragmentScope asked = stated ? impl::FragmentScope{*stated, &partFilter, nullptr, changedImage}
                                       : impl::FragmentScope{impl::FragmentContext::Sets::Held, &partFilter, changedImage};
    if (!n2io::StreamTraits<BoundedIOStream>::seek(*stream, 0u) || !loaded->load(stream, &asked)) {
        imageAlloc.deleteObject(loaded);
        return Status::LoadFailed;
    }
    if (asked.unanswered()) {
        imageAlloc.deleteObject(loaded);
        return Status::UnitNotResident;
    }
    loaded->setNextOrdinalFn(&nextOrdinal);
    loaded->setHasNextOrdinalsFn(&hasNextOrdinals);
    install(makeScopedImage(loaded, memRes));
    return Status::Ok;
}

Status Fragment::Impl::load(n2io::DatabaseId databaseId,
                            n2io::AssetId assetId,
                            n2io::FragmentId fragmentId,
                            const char* manifest,
                            std::size_t manifestSize,
                            n2io::RangedByteSource* source,
                            const ChangedPartitions& changed,
                            const n2io::ImageFilter* filter,
                            n2io::Mutex completionMutex) {
    PolyAllocator<format::StreamingImage> imageAlloc{memRes};
    format::StreamingImage* loaded =
        imageAlloc.newObject(databaseId, assetId, fragmentId, source, completionMutex, format::ImageAllocator{memRes});
    // The image a shell holds carries the extensions attached to it, which
    // `loaded` takes at its install alone.
    const n2io::ResidentImage* declaring = pImage ? pImage.get() : loaded;
    const filters::FragmentFilter partFilter{assetId, fragmentId, filter};
    impl::FragmentScope asked{impl::FragmentContext::Sets::Unread,
                              &partFilter,
                              changed.holds(assetId, fragmentId) ? declaring : nullptr};
    if (!loaded->init(manifest, manifestSize, &asked)) {
        imageAlloc.deleteObject(loaded);
        return Status::LoadFailed;
    }
    if (asked.unanswered()) {
        imageAlloc.deleteObject(loaded);
        return Status::UnitNotResident;
    }
    install(makeScopedImage(loaded, memRes));
    return Status::Ok;
}

Result Fragment::Impl::validateOrdinalCounters() const {
    const auto status =
        impl::validateOrdinalCounters<format::DNASchema>(pImage.get(), pImage->assetId(), pImage->fragmentId(), nullptr);
    if (status != Status::Ok) {
        return Result{status, 0u};
    }
    return driveExtensions(pImage.get(), [](ext::ExtensionDispatch& extension) {
        return extension.validate(ValidationTier::OrdinalCounters, nullptr);
    });
}

Result Fragment::Impl::convert(FileVersion target) {
    const auto verdict = n2io::convert<format::DNASchema>(pImage.get(), static_cast<n2io::VersionType>(target)).status;
    if (verdict != n2io::ConvertStatus::Converted) {
        return Result{ext::convertStatusOf(verdict), 0u};
    }
    return driveExtensions(pImage.get(), [target](ext::ExtensionDispatch& extension) { return extension.convert(target); });
}

Result Fragment::Impl::compactExtensions() {
    n2io::SizeType total = 0u;
    const auto driven = driveExtensions(pImage.get(), [&total](ext::ExtensionDispatch& extension) {
        const auto compacted = extension.compact();
        if (compacted) {
            total += compacted.data;
        }
        return compacted;
    });
    if (!driven) {
        return driven;
    }
    return Result{Status::Ok, total};
}

Fragment::Fragment(MemoryResource* memRes_) :
    pImpl{makeScoped(PolyAllocatorCreate<Impl>{memRes_}, PolyAllocatorDestroy<Impl>{memRes_}, ScopedImagePtr{}, memRes_)} {
}

Fragment* Fragment::create(MemoryResource* memRes) {
    // No backing yet: a content load installs the loaded image directly, an
    // authoring/reading touch materializes through Impl::image().
    PolyAllocator<Fragment> fragAlloc{memRes};
    Fragment* fragment = fragAlloc.allocateObject(1);
    new (fragment) Fragment(memRes);
    return fragment;
}

Fragment* Fragment::create(n2io::DatabaseId databaseId,
                           n2io::AssetId assetId,
                           n2io::FragmentId fragmentId,
                           MemoryResource* memRes) {
    // PersistentId packs assetId/fragmentId into 24-bit fields: a wider value
    // would make assigned PIDs encode a different identity than
    // image->assetId() reports.
    if (assetId > n2io::PersistentId::kAssetIdMask || fragmentId > n2io::PersistentId::kFragmentIdMask) {
        return nullptr;
    }
    Fragment* fragment = Fragment::create(memRes);
    fragment->pImpl->create(databaseId, assetId, fragmentId);
    return fragment;
}

// Single-partition content loads: gate the manifest, discover the identity
// tuple, install the backing once (only into an empty shell).
Result Fragment::load(const char* buffer, std::size_t size) {
    if (buffer == nullptr) {
        return Result{Status::NullArgument, 0u};
    }
    if (!n2io::validation::isValidHeader<format::DNASchema>(buffer, size)) {
        return Result{Status::InvalidHeader, 0u};
    }
    if (!n2io::validation::isValidIndexTable(buffer, size, size)) {
        return Result{Status::CorruptManifest, 0u};
    }
    const auto* view = n2io::viewAs<format::DNASchema>(buffer);
    n2io::AssetId aid{};
    n2io::FragmentId fid{};
    const auto partitions = countPartitions(view, aid, fid);
    if (partitions != 1u) {
        return Result{Status::NotSinglePartition, partitions};
    }
    if (!pImpl->replaceable() || pImpl->aliases(buffer, size)) {
        return Result{Status::LoadFailed, 0u};
    }
    if (!pImpl->load(view->header.databaseId, aid, fid, buffer, size)) {
        return Result{Status::LoadFailed, 0u};
    }
    return loadVerdict(view->header.version, pImpl->pImage->size());
}

Result Fragment::load(const char* manifest,
                      std::size_t manifestSize,
                      n2io::RangedByteSource* source,
                      const n2io::ImageFilter* filter,
                      n2io::Mutex completionMutex) {
    if (manifest == nullptr || source == nullptr) {
        return Result{Status::NullArgument, 0u};
    }
    if (!n2io::validation::isValidHeader<format::DNASchema>(manifest, manifestSize)) {
        return Result{Status::InvalidHeader, 0u};
    }
    if (!n2io::validation::isValidIndexTable(manifest, manifestSize, source->size())) {
        return Result{Status::CorruptManifest, 0u};
    }
    const auto* view = n2io::viewAs<format::DNASchema>(manifest);
    n2io::AssetId aid{};
    n2io::FragmentId fid{};
    const auto partitions = countPartitions(view, aid, fid);
    if (partitions != 1u) {
        return Result{Status::NotSinglePartition, partitions};
    }
    if (!pImpl->replaceable()) {
        return Result{Status::LoadFailed, 0u};
    }
    // The manifest's last read: the shell's backing, whose bytes it may be,
    // does not outlive the install.
    const n2io::VersionType stored = view->header.version;
    const ChangedPartitions changed{filter != nullptr ? &view->indexTable : nullptr, pImpl->memRes};
    const Status loaded =
        pImpl->load(view->header.databaseId, aid, fid, manifest, manifestSize, source, changed, filter, completionMutex);
    if (loaded != Status::Ok) {
        return Result{loaded, 0u};
    }
    return loadVerdict(stored, pImpl->pImage->size());
}

void Fragment::destroy(const Fragment* instance) {
    if (instance == nullptr) {
        return;
    }
    auto* fragment = const_cast<Fragment*>(instance);
    PolyAllocatorDestroy<Fragment>{fragment->pImpl->memRes}(fragment);
}

FileVersion Fragment::fileVersion() const {
    // Const bind: the non-const get(0) is a mutation entry a read-only
    // backing answers with null.
    const auto* image = pImpl->image();
    const auto* header = n2io::viewAs<const n2io::ImageHeader>(image->get(0));
    return static_cast<FileVersion>(header->version);
}

Result Fragment::convert(FileVersion target) {
    // The target ahead of the first touch, which authors a shell's backing.
    if (!convertible(target) || (pImpl->image()->traits() & n2io::traits::Mutable) == 0u || !convertible(fileVersion())) {
        return Result{Status::ConversionFailed, 0u};
    }
    auto* image = pImpl->image();
    Impl::Checkpoint checkpoint{PolyAllocator<char>{pImpl->memRes}};
    checkpoint.capture(image);
    const auto converted = pImpl->convert(target);
    if (!converted) {
        checkpoint.restore(image);
    }
    return converted;
}

n2io::FetchStatus Fragment::fetch(const n2io::ImageFilter* filter,
                                  n2io::ReadCallback cb,
                                  void* userData,
                                  n2io::CancelToken token) {
    const impl::FragmentScope scope{*this, filter};
    if (scope.answersUnheld(*this)) {
        return n2io::FetchStatus::Refused;
    }
    return pImpl->image()->fetch(scope.scope(), cb, userData, std::move(token));
}

namespace {

// The units `units` name, of the partition the asking evict holds: an
// image's evict asks about its own partition's entries alone.
// `versioned`: at the version each names, `units` sorted and searched, so
// an evict over N keys costs N log N however many a hostile image makes;
// else at any version, a caller's list scanned.
struct ListedUnits : n2io::ImageFilter {
    av::ConstArrayView<n2io::UnitKey> units;
    bool versioned;

    bool isUnitNeeded(const n2io::UnitQuery& unit, const n2io::FilterContext* /*context*/) const override {
        return names(n2io::UnitRangeQuery{unit});
    }

    bool isUnitRangeNeeded(const n2io::UnitRangeQuery& range, const n2io::FilterContext* /*context*/) const override {
        return names(range);
    }

    bool names(const n2io::UnitRangeQuery& range) const {
        if (versioned) {
            const auto at = std::lower_bound(units.begin(), units.end(), n2io::UnitKey{range.type, range.version, range.first});
            return at != units.end() && at->type == range.type && at->version == range.version && at->id <= range.last;
        }
        for (const auto& unit : units) {
            if (unit.type == range.type && range.first <= unit.id && unit.id <= range.last) {
                return true;
            }
        }
        return false;
    }
};

}  // namespace

namespace impl {

namespace {

// Evict filters select what to DROP - the inverse of load's keep - so this
// mirrors FragmentFilter rather than reusing it: foreign-partition units
// and the base schema's Required units never pass, so content never
// outlives its identity record and the ordinal counters stay monotonic. A
// unit n2io asks of under no declaration of its (type, version)
// (flags::Unknown) is asked of `filter` under the attached extensions'
// (AttachedUnitDeclarations): a flags filter reads a declared unit's
// declaration, never its entry's forged bit.
class EvictScope final : public n2io::ImageFilter {
public:
    EvictScope(const n2io::ResidentImage* image, const n2io::ImageFilter* filter_) :
        assetId{image->assetId()},
        fragmentId{image->fragmentId()},
        filter{filter_},
        attached{image} {
    }

    bool isUnitNeeded(const n2io::UnitQuery& unit, const n2io::FilterContext* context) const override {
        if (!evictable(n2io::UnitRangeQuery{unit})) {
            return false;
        }
        if (filter == nullptr) {
            return true;
        }
        if ((unit.flags & n2io::flags::Unknown) == 0u) {
            return filter->isUnitNeeded(unit, context);
        }
        return attached.isAttachedUnitNeeded(filter, unit, context);
    }

    bool isUnitRangeNeeded(const n2io::UnitRangeQuery& range, const n2io::FilterContext* context) const override {
        return evictable(range) && (filter == nullptr || filter->isUnitRangeNeeded(range, context));
    }

    // `filter`'s range, but the empty one where that is one key of a
    // Required type: the scope takes no unit of that type, so no entry is
    // worth asking, and every other one key keeps the walk's bisection.
    n2io::UnitKeyRange keyRange() const override {
        if (filter == nullptr) {
            return n2io::everyUnitKey();
        }
        const n2io::UnitKeyRange range = filter->keyRange();
        if (range.first == range.last && n2io::isRequiredUnit<format::DNASchema>(range.first.type)) {
            return n2io::UnitKeyRange{n2io::everyUnitKey().last, n2io::everyUnitKey().first};
        }
        return range;
    }

private:
    bool evictable(const n2io::UnitRangeQuery& range) const {
        return range.assetId == assetId && range.fragmentId == fragmentId && !n2io::isRequiredUnit<format::DNASchema>(range.type);
    }

    n2io::AssetId assetId;
    n2io::FragmentId fragmentId;
    const n2io::ImageFilter* filter;
    mutable AttachedUnitDeclarations attached;
};

}  // namespace

n2io::SizeType evictPartitionUnits(n2io::ResidentImage* image, const n2io::ImageFilter* filter) {
    const EvictScope scope{image, filter};
    N2IO_IGNORE_USELESS_CAST_PUSH
    return static_cast<n2io::SizeType>(image->evict(&scope));
    N2IO_IGNORE_USELESS_CAST_POP
}

}  // namespace impl

Result Fragment::evict(const n2io::ImageFilter* filter) {
    const impl::FragmentScope scoped{*this, filter};
    if (scoped.answersUnheld(*this)) {
        return Result{Status::UnitNotResident, 0u};
    }
    // The walk finds what the evict takes, a unit it skips as not Ready
    // among them (one in flight has its read cancelled): nothing found, no
    // evict. A unit evicted is not one the clean finds changed, so the
    // Derived units go with a unit that is not Derived here.
    struct Source {
        impl::AttachedUnitDeclarations attached;
        bool any;
        bool taken;

        void operator()(const n2io::Index& idx) {
            any = true;
            taken = taken || (attached.queryOf<format::DNASchema>(idx, nullptr).flags & n2io::flags::Derived) == 0u;
        }
    };
    n2io::ResidentImage* image = pImpl->image();
    const impl::EvictScope scope{image, scoped.scope()};
    Source source{impl::AttachedUnitDeclarations{image}, false, false};
    const n2io::SizeType skipped =
        n2io::walk::forEachPartitionUnit<format::DNASchema>(image, assetId(), fragmentId(), &scope, source);
    if (!source.any && skipped == 0u) {
        return Result{Status::Ok, 0u};
    }
    N2IO_IGNORE_USELESS_CAST_PUSH
    auto evicted = static_cast<n2io::SizeType>(image->evict(&scope));
    N2IO_IGNORE_USELESS_CAST_POP
    if (source.taken && cleanable(image)) {
        const n2io::UnitFlagsFilter derived{n2io::flags::Derived, n2io::flags::None};
        evicted += impl::evictPartitionUnits(image, &derived);
    }
    return Result{Status::Ok, evicted};
}

Result Fragment::compact(CompactInfo* info) {
    const auto base = n2io::compact<format::DNASchema>(pImpl->image(), PolyAllocator<char>{pImpl->memRes});
    const auto extensions = pImpl->compactExtensions();
    if (info != nullptr) {
        *info = CompactInfo{};
    }
    if (!extensions) {
        return extensions;
    }
    if (info != nullptr) {
        // The attached extensions are asked unit by unit, not for a count
        // each to subtract from the base's: two of them may declare one
        // unit (two wrappers of one schema).
        const bool counted =
            base.status == n2io::CompactStatus::Compacted && (base.undeclaredUnits == 0u || !pImpl->hasExtensions());
        info->undeclaredUnits =
            counted ? base.undeclaredUnits : impl::undeclaredUnits<format::DNASchema>(*this, nullptr, impl::Pass::Base).numUnits;
    }
    return Result{Status::Ok, base.reclaimed + extensions.data};
}

std::uint64_t Fragment::residentSize() const {
    auto* image = pImpl->image();
    if ((image->traits() & n2io::traits::Reloadable) != 0u) {
        // The image's tally, kept under its completion mutex and of this
        // partition alone; on the other backings the image sums every
        // partition of the table it views, so the walk below asks.
        return image->residentSize();
    }
    struct Sink : n2io::Enumerator {
        std::uint64_t total;
        Sink() :
            total{0u} {
        }
        bool visit(n2io::Unit u) override {
            if (u.status() == n2io::UnitStatus::Ready) {
                total += u.size();
            }
            return true;
        }
    };
    Sink sink;
    image->enumerate(&sink);
    return sink.total;
}

bool Fragment::enumerate(n2io::Enumerator* sink, const n2io::ImageFilter* filter) const {
    if (sink == nullptr) {
        return false;
    }
    impl::AttachedUnitDeclarations attached{*this};
    auto declaredBeside = [&attached](const n2io::Index& idx) { return attached.declares(idx.type, idx.version); };
    const auto* image = static_cast<const n2io::ImageImpl*>(pImpl->image());
    const impl::FragmentScope scope{*this, filter};
    if (scope.answersUnheld(*this)) {
        return false;
    }
    struct Kept final : n2io::Enumerator {
        n2io::Enumerator* sink;
        const impl::FragmentScope* scope;
        n2io::AssetId assetId;
        n2io::FragmentId fragmentId;
        const n2io::IndexTable* table;
        impl::AttachedUnitDeclarations* attached;

        Kept(n2io::Enumerator* sink_,
             const impl::FragmentScope* scope_,
             n2io::AssetId assetId_,
             n2io::FragmentId fragmentId_,
             const n2io::IndexTable* table_,
             impl::AttachedUnitDeclarations* attached_) :
            sink{sink_},
            scope{scope_},
            assetId{assetId_},
            fragmentId{fragmentId_},
            table{table_},
            attached{attached_} {
        }

        bool visit(n2io::Unit unit) override {
            return !scope->isUnitNeeded(attached->queryOf<format::DNASchema>(unit.type(),
                                                                             unit.version(),
                                                                             unit.id(),
                                                                             assetId,
                                                                             fragmentId,
                                                                             unit.flags(),
                                                                             table),
                                        nullptr) ||
                   sink->visit(unit);
        }
    };
    Kept kept{sink, &scope, assetId(), fragmentId(), n2io::indexTableOf(static_cast<const n2io::Image*>(image)), &attached};
    // One call site: a second inlined copy of the walk leaves gcc the
    // per-unit schema dispatch out of line.
    n2io::Enumerator& target = filter != nullptr ? static_cast<n2io::Enumerator&>(kept) : *sink;
    n2io::impl::enumerate<format::DNASchema>(image, target, declaredBeside);
    return true;
}

void Fragment::release() {
    pImpl->image()->release();
}

namespace {

// The one body of the unit() overloads, instantiated once per access and
// coordinate, so no overload's cost rests on the compiler inlining another;
// `coordinate` picks the IndexTable lookup. A miss leaves through the access
// exit too: an invalid ReadOnly handle refuses setFlags rather than reaching
// its null image.
template<class TAccess, class... TCoordinate>
n2io::Unit unitOf(n2io::ResidentImage* image, TCoordinate... coordinate) {
    n2io::Unit unit;
    const auto* indexTable = n2io::indexTableOf(static_cast<const n2io::Image*>(image));
    const n2io::Index* idx =
        indexTable == nullptr ? nullptr : indexTable->get(coordinate..., image->assetId(), image->fragmentId());
    if (idx != nullptr) {
        unit = n2io::Unit{image, static_cast<std::uint32_t>(idx - indexTable->indices.data())};
    }
    return std::is_same<TAccess, ReadOnly>::value ? unit.asReadOnly() : unit;
}

}  // namespace

n2io::Unit Fragment::unit(n2io::UnitType type, n2io::UnitId unitId) {
    return unitOf<ReadWrite>(pImpl->image(), type, unitId);
}

n2io::Unit Fragment::unit(n2io::UnitType type, n2io::UnitId unitId) const {
    return unitOf<ReadOnly>(pImpl->image(), type, unitId);
}

n2io::Unit Fragment::unit(n2io::UnitKey key) const {
    return unitOf<ReadOnly>(pImpl->image(), key);
}

bool Fragment::dirty() const {
    const auto* image = pImpl->image();
    return hasIndexFlags(image, n2io::flags::Dirty) || ((image->traits() & n2io::traits::Reloadable) == 0u && hasSlack(image));
}

Result Fragment::save(BoundedIOStream* stream, SavePolicy policy, const n2io::ImageFilter* filter) const {
    if (stream == nullptr) {
        return Result{Status::NullArgument, 0u};
    }
    if (policy == SavePolicy::Canonical && cleanable(pImpl->image())) {
        return Result{Status::InvalidSavePolicy, 0u};
    }
    // What is left writes nothing into the fragment; one implementation
    // serves both access paths.
    return const_cast<Fragment*>(this)->save(stream, policy, filter);
}

av::ConstArrayView<char> Fragment::bytes() const {
    const auto* image = pImpl->image();
    if ((image->traits() & n2io::traits::Reloadable) != 0u) {
        return av::ConstArrayView<char>{};
    }
    N2IO_IGNORE_USELESS_CAST_PUSH
    return av::ConstArrayView<char>{image->get(0), static_cast<std::size_t>(image->size())};
    N2IO_IGNORE_USELESS_CAST_POP
}

Result Fragment::save(BoundedIOStream* stream, SavePolicy policy, const n2io::ImageFilter* filter) {
    if (stream == nullptr) {
        return Result{Status::NullArgument, 0u};
    }
    if (policy == SavePolicy::Canonical) {
        if (filter != nullptr) {
            const impl::FragmentScope asked{*this, filter};
            if (asked.answersUnheld(*this)) {
                return Result{Status::UnitNotResident, 0u};
            }
        }
        if (pImpl->hasExtensions() && !cleanable(pImpl->image())) {
            return Result{Status::ImmutableBacking, 0u};
        }
        const auto traitBits = pImpl->image()->traits();
        const bool reloadable = (traitBits & n2io::traits::Reloadable) != 0u;
        const bool wholeBacking = !reloadable && filter == nullptr && !hasForeignEntries(pImpl->image());
        // The caller's filter rides inside FragmentFilter so its keep holds
        // on the save side too; without it a filter that sheds the identity
        // record emits a zero-partition blob no load accepts.
        filters::FragmentFilter partFilter{assetId(), fragmentId(), filter};

        // Whole-backing fast path: a Mutable backing cleans in place, then
        // writes its live bytes; an immutable backing cannot clean, so slack,
        // a runtime flag or non-zero padding sends its bytes through a Mutable
        // twin. Short of the twin it constructs no container: under MSVC's
        // debug iterators even an empty one allocates.
        if (wholeBacking) {
            const bool mutableImage = (traitBits & n2io::traits::Mutable) != 0u;
            n2io::ResidentImage* img = pImpl->image();
            if (mutableImage && !n2io::validation::hasValidIndexLength(img)) {
                return Result{Status::SaveFailed, 0u};
            }
            const DirtyUnits marked{{&img, 1u}, pImpl->memRes};
            const auto compacted = pImpl->compactExtensions();
            if (!compacted) {
                return compacted;
            }
            if (mutableImage) {
                cleanMutableSources({&img, 1u}, pImpl->memRes);
                const Result written = writeLiveBytes(img, stream);
                if (!written) {
                    marked.restore();
                }
                return written;
            }
            const n2io::ResidentImage* immutable = img;  // the read side: get() on the mutable side asserts
            if (!hasIndexFlags(immutable, n2io::kRuntimeFlagsMask) && !hasSlack(immutable) &&
                !n2io::hasNonZeroPadding<format::DNASchema>(immutable)) {
                return writeLiveBytes(immutable, stream);
            }
            PolyAllocator<format::ReadWriteImage> imageAlloc{pImpl->memRes};
            format::ReadWriteImage* twin = imageAlloc.newObject(databaseId(), assetId(), fragmentId(), pImpl->memRes);
            N2IO_IGNORE_USELESS_CAST_PUSH
            BytesStream bytes{immutable->get(0), static_cast<std::size_t>(immutable->size()), 0u};
            N2IO_IGNORE_USELESS_CAST_POP
            Result written{Status::SaveFailed, 0u};
            if (twin->load(&bytes, &partFilter)) {
                n2io::ResidentImage* cleaned = twin;
                cleanMutableSources({&cleaned, 1u}, pImpl->memRes);
                written = writeLiveBytes(cleaned, stream);
            }
            imageAlloc.deleteObject(twin);
            return written;
        }

        n2io::ResidentImage* source = pImpl->image();
        pma::Vector<PartitionKey> survivors{PolyAllocator<PartitionKey>{pImpl->memRes}};
        {
            const impl::FragmentScope admitting = filter != nullptr
                                                      ? impl::FragmentScope{*this, &partFilter}
                                                      : impl::FragmentScope{impl::FragmentContext::Sets::Held, &partFilter};
            const Result admitted = admitSourceSet({&source, 1u}, &admitting, SavePolicy::Canonical, &survivors);
            if (!admitted) {
                return admitted;
            }
        }
        const DirtyUnits marked{{&source, 1u}, pImpl->memRes};
        const auto compacted = pImpl->compactExtensions();
        if (!compacted) {
            return compacted;
        }
        cleanMutableSources({&source, 1u}, pImpl->memRes);
        // Read after the clean, which moves the Descriptor; asked of `filter` alone.
        const impl::FragmentScope scope = filter != nullptr ? impl::FragmentScope{*this, &partFilter}
                                                            : impl::FragmentScope{impl::FragmentContext::Sets::Held, &partFilter};
        const Result written = saveSourceSet({&source, 1u},
                                             filter != nullptr ? &scope : nullptr,
                                             SavePolicy::Canonical,
                                             survivors,
                                             stream,
                                             pImpl->memRes);
        if (!written) {
            marked.restore();
        }
        return written;
    }
    if (filter != nullptr) {
        return Result{Status::InvalidSavePolicy, 0u};
    }
    const auto traitBits = pImpl->image()->traits();
    if ((traitBits & n2io::traits::Reloadable) != 0u) {
        return Result{Status::InvalidSavePolicy, 0u};
    }
    // The merged writer's partition scope drops sibling partitions while
    // still copying entries and payloads as stored.
    if (hasForeignEntries(pImpl->image())) {
        n2io::ResidentImage* source = pImpl->image();
        pma::Vector<PartitionKey> survivors{PolyAllocator<PartitionKey>{pImpl->memRes}};
        const Result admitted = admitSourceSet({&source, 1u}, nullptr, SavePolicy::Verbatim, &survivors);
        if (!admitted) {
            return admitted;
        }
        return saveSourceSet({&source, 1u}, nullptr, SavePolicy::Verbatim, survivors, stream, pImpl->memRes);
    }
    return writeLiveBytes(const_cast<const n2io::ResidentImage*>(pImpl->image()), stream);
}

Result Fragment::clean() {
    if (!cleanable(pImpl->image())) {
        return Result{Status::ImmutableBacking, 0u};
    }
    const auto compacted = pImpl->compactExtensions();
    if (!compacted) {
        return compacted;
    }
    n2io::ResidentImage* img = pImpl->image();
    const auto before = img->size();
    cleanMutableSources({&img, 1u}, pImpl->memRes);
    return Result{Status::Ok, compacted.data + (before - img->size())};
}

Result peekManifest(BoundedIOStream* stream, pma::Vector<char, format::ImageAllocator>& manifest) {
    using Traits = n2io::StreamTraits<BoundedIOStream>;
    constexpr std::size_t kHeadSize = sizeof(n2io::ImageHeader);
    constexpr std::size_t kTableSize = sizeof(n2io::IndexTable);
    if (!Traits::seek(*stream, 0u)) {
        return Result{Status::LoadFailed, 0u};
    }
    manifest.resize(kHeadSize + kTableSize);
    if (!Traits::read(*stream, manifest.data(), kHeadSize)) {
        return Result{Status::LoadFailed, 0u};
    }
    if (!n2io::validation::isValidHeader<format::DNASchema>(manifest.data(), kHeadSize)) {
        return Result{Status::InvalidHeader, 0u};
    }
    if (!Traits::read(*stream, manifest.data() + kHeadSize, kTableSize)) {
        return Result{Status::LoadFailed, 0u};
    }
    // Read before the resize below, which may invalidate this interior
    // pointer.
    const auto* indexTable = n2io::viewAs<n2io::IndexTable>(manifest.data() + kHeadSize);
    const auto indicesLength = indexTable->indices.length();
    const auto indicesRelOffset = indexTable->indices.offset();
    if (indicesRelOffset < 0) {
        return Result{Status::CorruptManifest, 0u};
    }
    // 64-bit throughout until the extent is validated against the stream and
    // the host; only then narrowed.
    const n2io::SizeType indicesStreamOffset =
        kHeadSize + offsetof(n2io::IndexTable, indices) + static_cast<n2io::SizeType>(indicesRelOffset);
    const auto streamSize = Traits::size(*stream);
    if (streamSize < indicesStreamOffset || indicesLength > (streamSize - indicesStreamOffset) / sizeof(n2io::Index)) {
        return Result{Status::CorruptManifest, 0u};
    }
    const n2io::SizeType indicesBytes = n2io::SizeType{indicesLength} * sizeof(n2io::Index);
    const n2io::SizeType manifestEnd = indicesStreamOffset + indicesBytes;
    if (!addressable(manifestEnd, manifest)) {
        return Result{Status::LoadFailed, 0u};
    }
    N2IO_IGNORE_USELESS_CAST_PUSH
    const auto indicesStart = static_cast<std::size_t>(indicesStreamOffset);
    const auto indicesSize = static_cast<std::size_t>(indicesBytes);
    N2IO_IGNORE_USELESS_CAST_POP
    manifest.resize(indicesStart + indicesSize);
    if (!Traits::seek(*stream, indicesStreamOffset)) {
        return Result{Status::LoadFailed, 0u};
    }
    if (!Traits::read(*stream, manifest.data() + indicesStart, indicesSize)) {
        return Result{Status::LoadFailed, 0u};
    }
    if (!n2io::validation::isValidIndexTable(manifest.data(), manifest.size(), streamSize)) {
        return Result{Status::CorruptManifest, 0u};
    }
    return Result{};
}

Result Fragment::load(BoundedIOStream* stream, const n2io::ImageFilter* filter) {
    if (stream == nullptr) {
        return Result{Status::NullArgument, 0};
    }
    pma::Vector<char, format::ImageAllocator> manifest{format::ImageAllocator{pImpl->memRes}};
    {
        const auto peeked = peekManifest(stream, manifest);
        if (!peeked) {
            return peeked;
        }
    }
    const auto* view = n2io::viewAs<format::DNASchema>(manifest.data());
    n2io::AssetId aid{};
    n2io::FragmentId fid{};
    const auto partitions = countPartitions(view, aid, fid);
    if (partitions != 1u) {
        return Result{Status::NotSinglePartition, partitions};
    }
    const ChangedPartitions changed{filter != nullptr ? &view->indexTable : nullptr, pImpl->memRes};
    if (!pImpl->pImage) {
        const Status loaded = pImpl->load(view->header.databaseId, aid, fid, stream, changed, filter);
        if (loaded != Status::Ok) {
            return Result{loaded, 0u};
        }
        // A never-backed shell carries no extension (a wrapper materialises
        // the shell it attaches to), so this is the base schema's gate over
        // the installed backing; a refusal destroys it and the shell stays
        // never-backed.
        const auto validated = pImpl->validateOrdinalCounters();
        if (!validated) {
            pImpl->pImage.reset();
            return validated;
        }
        return loadVerdict(view->header.version, pImpl->pImage->size());
    }
    if ((traits() & n2io::traits::Mutable) == 0u) {
        return Result{Status::ImmutableBacking, 0};
    }
    Impl::Checkpoint checkpoint{PolyAllocator<char>{pImpl->memRes}};
    return pImpl->reload(view->header.databaseId, aid, fid, stream, changed, filter, this, checkpoint);
}

Result Fragment::Impl::requireTakeable(const Impl& giving) const {
    if (!giving.pImage || (giving.pImage->traits() & n2io::traits::Mutable) == 0u) {
        return Result{Status::LoadFailed, 0u};
    }
    if (pImage && (pImage->traits() & n2io::traits::Mutable) == 0u) {
        return Result{Status::ImmutableBacking, 0u};
    }
    return Result{};
}

Result Fragment::Impl::take(const Impl& giving, Checkpoint& checkpoint) {
    const bool shell = !pImage;
    image();
    const n2io::ResidentImage* given = giving.pImage.get();
    N2IO_IGNORE_USELESS_CAST_PUSH
    BytesStream bytes{given->get(0), static_cast<std::size_t>(given->size()), 0u};
    N2IO_IGNORE_USELESS_CAST_POP
    const auto loaded = reload(given->databaseId(),
                               given->assetId(),
                               given->fragmentId(),
                               &bytes,
                               ChangedPartitions{nullptr, memRes},
                               nullptr,
                               nullptr,
                               checkpoint);
    if (shell && !loaded.supported()) {
        pImage.reset();
    }
    return loaded;
}

Result Fragment::load(Fragment* source) {
    if (source == nullptr) {
        return Result{Status::NullArgument, 0u};
    }
    Impl& giving = *source->pImpl;
    if (source == this || giving.hasExtensions() || giving.held) {
        return Result{Status::LoadFailed, 0u};
    }
    const auto taking = pImpl->requireTakeable(giving);
    if (!taking) {
        return taking;
    }
    // An image allocates from the resource it was created on: the object
    // moves only into a fragment of that resource.
    if (!pImpl->pImage && giving.memRes == pImpl->memRes) {
        pImpl->install(std::move(giving.pImage));
        return loadVerdict(static_cast<n2io::VersionType>(fileVersion()), pImpl->pImage->size());
    }
    Impl::Checkpoint checkpoint{PolyAllocator<char>{pImpl->memRes}};
    const auto loaded = pImpl->take(giving, checkpoint);
    if (loaded.supported()) {
        giving.pImage.reset();
    }
    return loaded;
}

std::uint32_t Fragment::unitIdSpan() const {
    struct UnitIdScan : n2io::Enumerator {
        std::uint32_t maxUnitId = 0;
        bool haveAny = false;
        bool visit(n2io::Unit u) override {
            // The metadata unit (on every fragment) is not a point on the
            // unit-id axis; the other singletons sit at id 0.
            if (u.type() == format::FragmentMetadataUnit::type()) {
                return true;
            }
            const auto id = u.id();
            if (!haveAny || id > maxUnitId) {
                maxUnitId = id;
                haveAny = true;
            }
            return true;
        }
    };
    UnitIdScan scan;
    pImpl->image()->enumerate(&scan);
    if (!scan.haveAny) {
        return 0u;
    }
    // Saturate rather than wrap to 0, which would hide every chunk from
    // span-based verdicts.
    const auto ceiling = std::numeric_limits<std::uint32_t>::max();
    return scan.maxUnitId == ceiling ? ceiling : scan.maxUnitId + 1u;
}

namespace {

// The schema's unit types at the file version, each once (a version chain
// declares a type more than once) with the UnitVersion that file version
// selects, in schema order - the image order of the units they name - as
// the declaration of the UnitVersion selected.
struct DeclaredUnitTypes {
    n2io::VersionType fileVersion;
    n2io::UnitMetadata declarations[impl::UnitPackLength<format::DNASchema::Units>::value];
    std::size_t length;

    template<class TUnit>
    void operator()() {
        if (TUnit::fileVersion() > fileVersion) {
            return;
        }
        for (std::size_t i = 0u; i < length; ++i) {
            if (declarations[i].type == TUnit::type()) {
                // Highest-leq: the later declaration at a higher file
                // version takes the type over.
                declarations[i] = n2io::walk::unitMetadataOf<TUnit>();
                return;
            }
        }
        declarations[length] = n2io::walk::unitMetadataOf<TUnit>();
        ++length;
    }
};

}  // namespace

Result Fragment::insert(av::ArrayView<n2io::UnitKey> units) {
    auto* image = pImpl->image();
    if ((image->traits() & n2io::traits::Mutable) == 0u) {
        return Result{Status::ImmutableBacking, 0u};
    }
    if (units.size() == 0u) {
        return Result{Status::Ok, 0u};
    }
    const auto fileVersion = static_cast<n2io::VersionType>(this->fileVersion());
    for (const auto& unit : units) {
        if (unit.version != fileVersion) {
            return Result{Status::UnknownUnit, 0u};
        }
    }
    N2IO_IGNORE_USELESS_CAST_PUSH
    const auto numUnits = n2io::sortUnitKeys<format::DNASchema>(units.data(), static_cast<n2io::LengthType>(units.size()));
    N2IO_IGNORE_USELESS_CAST_POP
    const auto verdict = static_cast<n2io::ImageImpl*>(image)->onUnitsMissing(units.data(), numUnits);
    // A guard: sorted here at one file version, the list is in every
    // attached schema's table order.
    assert(verdict != n2io::UnitInsertStatus::Unordered && "Fragment::insert: a list sorted here checked out of order");
    switch (verdict) {
    case n2io::UnitInsertStatus::Inserted:
        return Result{Status::Ok, numUnits};
    case n2io::UnitInsertStatus::NotMutable:
        return Result{Status::ImmutableBacking, 0u};
    case n2io::UnitInsertStatus::Unaddressable:
        return Result{Status::Unaddressable, 0u};
    case n2io::UnitInsertStatus::Present:
    case n2io::UnitInsertStatus::Unordered:
        return Result{Status::Collision, 0u};
    case n2io::UnitInsertStatus::UnknownType:
    case n2io::UnitInsertStatus::PredatesDeclaration:
        break;
    }
    return Result{Status::UnknownUnit, 0u};
}

// The units to create, walked twice: counted - the store's ceiling held
// against that count, nothing allocated before it - then listed, the key
// list the one scratch, on the fragment's memory resource. The schema
// declares its units in type order, so the list is in table order as built
// and the list form's sort finds it so.
Result Fragment::insert(const n2io::ImageFilter* filter) {
    auto* image = pImpl->image();
    if ((image->traits() & n2io::traits::Mutable) == 0u) {
        return Result{Status::ImmutableBacking, 0u};
    }
    // An ungated load's forged columns: refused before the walk, as the
    // assign preflight refuses a forged counter.
    const impl::FragmentContext read{*this};
    if (read.sets == impl::FragmentContext::Sets::Unread) {
        return Result{Status::CorruptUnit, 0u};
    }
    const impl::FragmentScope scope{*this, filter};
    if (scope.answersUnheld(*this)) {
        return Result{Status::UnitNotResident, 0u};
    }
    const LODSets& sets = read.statement;
    if (sets.numChunks() == 0u) {
        return Result{Status::Ok, 0u};
    }
    const auto fileVersion = static_cast<n2io::VersionType>(this->fileVersion());
    DeclaredUnitTypes declared{fileVersion, {}, 0u};
    format::DNASchema::forEachUnit(declared);
    const auto* indexTable = n2io::indexTableOf(image);
    const n2io::AssetId assetId = image->assetId();
    const n2io::FragmentId fragmentId = image->fragmentId();
    const auto forEachMissing = [&](pma::Vector<n2io::UnitKey>* units) {
        std::uint64_t missing = 0u;
        for (std::size_t i = 0u; i < declared.length; ++i) {
            const n2io::UnitMetadata& declaration = declared.declarations[i];
            const bool partitioned = (declaration.flags & n2io::flags::Partitioned) != 0u;
            const std::size_t span = partitioned ? sets.numChunks() : 1u;
            for (std::size_t chunk = 0u; chunk < span; ++chunk) {
                const auto id = static_cast<n2io::UnitId>(chunk);
                LODSet set{};
                if (partitioned && (!sets.setOf(id, &set) || set.span.first > set.span.last)) {
                    continue;
                }
                if (indexTable->get(declaration.type, id, assetId, fragmentId) != nullptr) {
                    continue;
                }
                // A query stating no table: the units a closure needs beside
                // this one are created by this insert, none of them stored yet.
                if (filter != nullptr && !scope.isUnitNeeded(n2io::UnitQuery{declaration.type,
                                                                             declaration.version,
                                                                             id,
                                                                             assetId,
                                                                             fragmentId,
                                                                             n2io::FlagsType{0u},
                                                                             &declaration,
                                                                             nullptr},
                                                             nullptr)) {
                    continue;
                }
                ++missing;
                if (units != nullptr) {
                    units->push_back(n2io::UnitKey{declaration.type, fileVersion, id});
                }
            }
        }
        return missing;
    };
    const std::uint64_t missing = forEachMissing(nullptr);
    if (missing == 0u) {
        return Result{Status::Ok, 0u};
    }
    if (missing > std::numeric_limits<n2io::LengthType>::max() - indexTable->indices.length()) {
        return Result{Status::Unaddressable, 0u};
    }
    pma::Vector<n2io::UnitKey> units{PolyAllocator<n2io::UnitKey>{pImpl->memRes}};
    units.reserve(static_cast<std::size_t>(missing));
    N2IO_UNUSED(forEachMissing(&units));
    return insert(av::ArrayView<n2io::UnitKey>{units.data(), units.size()});
}

Result Fragment::evict(av::ConstArrayView<n2io::UnitKey> units) {
    ListedUnits listed{};
    listed.units = units;
    return evict(&listed);
}

n2io::AssetId Fragment::assetId() const {
    return pImpl->image()->assetId();
}

n2io::FragmentId Fragment::fragmentId() const {
    return pImpl->image()->fragmentId();
}

n2io::DatabaseId Fragment::databaseId() const {
    return pImpl->image()->databaseId();
}

n2io::FlagsType Fragment::traits() const {
    return pImpl->image()->traits();
}

namespace ext {

n2io::ResidentImage* Backing::image(Fragment* fragment) {
    return fragment->pImpl->image();
}

const n2io::ResidentImage* Backing::image(const Fragment* fragment) {
    return fragment->pImpl->image();
}

}  // namespace ext

namespace {

// Persisted ordinal counters are attacker bytes; a cell past kMaxOrdinal
// would drive the next assignment's dense ordinalToSlot growth toward the
// 32-bit worst case. Runs right after the n2io layout gate over `entries`,
// which bounds the array's span and makes these reads safe; a unit that
// gate did not check is not read here either.
bool hasValidOrdinalCounters(const n2io::ResidentImage* image, n2io::validation::EntryScope entries) {
    const auto* metadataIdx = indexOf<format::FragmentMetadataUnit>(image, 0);
    if (metadataIdx == nullptr ||
        !entries.admits(n2io::impl::IndexQuery{n2io::indexTableOf(static_cast<const n2io::Image*>(image))}.of<format::DNASchema>(
            *metadataIdx))) {
        return true;  // nothing assigns, nothing to gate
    }
    const auto counterArrayOffset =
        metadataIdx->offset(image->get(0)) + offsetof(format::FragmentMetadataUnit, nextOrdinalByObjectType);
    const auto* arr = reinterpret_cast<const n2io::Array<std::uint32_t>*>(image->get(counterArrayOffset));
    const auto length = arr->length();
    for (n2io::LengthType i = 0; i < length; ++i) {
        // A fully exhausted counter legitimately rests one past the ceiling
        // (the next assignment refuses); anything beyond is forged.
        if (arr->data()[i] > n2io::kMaxOrdinal + 1u) {
            return false;
        }
    }
    return true;
}

// Runs right after the n2io layout gate over `entries`, which bounds the
// unit's struct prefix and makes the read safe.
bool hasValidNumLODs(const n2io::ResidentImage* image, n2io::validation::EntryScope entries) {
    const auto* descriptorIdx = indexOf<format::DescriptorUnit>(image, 0);
    if (descriptorIdx == nullptr ||
        !entries.admits(n2io::impl::IndexQuery{n2io::indexTableOf(static_cast<const n2io::Image*>(image))}.of<format::DNASchema>(
            *descriptorIdx))) {
        return true;  // unauthored: nothing walks a declared axis
    }
    const auto countOffset = descriptorIdx->offset(image->get(0)) + offsetof(format::DescriptorUnit, numLODs);
    return *reinterpret_cast<const std::uint32_t*>(image->get(countOffset)) <= kMaxNumLODs;
}

// The base schema's unit records handed to the file version rule's fold, a
// measured exception to the schema walk: the walk's own record function
// (n2io::walk::unitMetadataOf), the declared trees left out - the walk in
// its place costs validate(IndexTable) 137 to 188 times the instructions
// (callgrind, gcc-11 -O3). A record of another type is passed by ahead of
// onUnitBegin, which gcc-11 no longer inlines: measured, the call for every
// record costs validate(IndexTable) three times the instructions. `type`
// is the fold's, held by value: no call can change it.
// The validation's own, deliberately parallel to impl::foldUnitRecords.
struct BaseUnitRecords {
    UnitDeclarations* declarations;
    n2io::UnitType type;

    template<class TUnit>
    void operator()() {
        if (TUnit::type() == type) {
            declarations->onUnitBegin(n2io::walk::unitMetadataOf<TUnit>());
        }
    }
};

// The file version rule and the declared-bits rule over the partition's entries:
// the base schema's unit records folded and, for a type it does not
// declare, the attached extensions' walk, whose refusal is the verdict. A
// type the base schema declares is held to its declarations alone,
// whatever an extension declares of it.
Result validateSelectedUnitVersions(const Fragment& fragment, const n2io::ResidentImage* image) {
    const auto fileVersion = n2io::viewAs<const n2io::ImageHeader>(image->get(0))->version;
    const n2io::IndexTable* indexTable = n2io::indexTableOf(static_cast<const n2io::Image*>(image));
    if (indexTable == nullptr) {
        return Result{};
    }
    const n2io::AssetId assetId = image->assetId();
    const n2io::FragmentId fragmentId = image->fragmentId();
    n2io::UnitType type{};
    n2io::VersionType version{};
    bool folded = false;
    bool declared = false;
    n2io::FlagsType declaredFlags{};
    const n2io::LengthType numEntries = indexTable->indices.length();
    for (n2io::LengthType slot = 0u; slot < numEntries; ++slot) {
        const n2io::Index& idx = indexTable->indices.data()[slot];
        if (idx.assetId != assetId || idx.fragmentId != fragmentId) {
            continue;
        }
        if (!folded || idx.type != type || idx.version != version) {
            UnitDeclarations declarations{idx.type, idx.version, static_cast<FileVersion>(fileVersion)};
            BaseUnitRecords base{&declarations, idx.type};
            format::DNASchema::forEachUnit(base);
            if (!declarations.typeDeclared) {
                const Result attached = impl::introspect(fragment, declarations, impl::Pass::Delta);
                if (!attached) {
                    return attached;
                }
            }
            if (!declarations.selects()) {
                return Result{Status::MixedFileVersions, 0u};
            }
            type = idx.type;
            version = idx.version;
            declared = declarations.declared;
            declaredFlags = declarations.declaration.flags;
            folded = true;
        }
        // An entry of a declared (type, version) carries the declared bits
        // exactly as its declaration states them: a forged or stripped
        // Derived lets a verb evict a unit it must keep or leave stale one it
        // must evict, a forged or stripped Partitioned or Required makes a
        // reader without the declaring extension filter the unit by the wrong
        // kind or keep it by a false claim. No fetch writes the entry's word:
        // it is read in place on every backing.
        if (declared && (idx.flags & n2io::kDeclaredFlagsMask) != (declaredFlags & n2io::kDeclaredFlagsMask)) {
            return Result{Status::CorruptManifest, 0u};
        }
    }
    return Result{};
}

// The Units a validate over a streaming backing, whose table holds its own
// partition alone, checks: those `named` names, and the Units of each
// Required type of which one that `named` does not name is Ready. Its load
// keeps a Required Unit's slot and fetches its payload like any other, so
// FragmentFilter's keep of a Required type holds there only while one of
// its Units is resident. Asked again between two gates, a Unit that landed
// behind the layout gate would reach the reads that gate bounds.
class ResidentRequiredFilter : public n2io::ImageFilter {
public:
    ResidentRequiredFilter(const n2io::ResidentImage* image, const n2io::ImageFilter* named_) :
        named{named_},
        held{types, 0u} {
        // A null `named` asks nothing: the filter holds no Required type.
        if (image == nullptr || named == nullptr) {
            return;
        }
        const n2io::IndexTable* indexTable = n2io::indexTableOf(static_cast<const n2io::Image*>(image));
        if (indexTable == nullptr) {
            return;
        }
        const auto& indices = indexTable->indices;
        n2io::impl::IndexQuery query{indexTable};
        for (n2io::LengthType i = 0u; i < indices.length(); ++i) {
            const n2io::Index& idx = indices[i];
            const n2io::UnitQuery& unit = query.of<format::DNASchema>(idx);
            if (n2io::isRequiredUnit<format::DNASchema>(idx.type) && !held.isUnitNeeded(unit, nullptr) &&
                image->status(i) == n2io::UnitStatus::Ready && !named->isUnitNeeded(unit, nullptr)) {
                types[held.length++] = idx.type;
            }
        }
    }

    ResidentRequiredFilter(const ResidentRequiredFilter&) = delete;
    ResidentRequiredFilter& operator=(const ResidentRequiredFilter&) = delete;

    bool isUnitNeeded(const n2io::UnitQuery& unit, const n2io::FilterContext* context) const override {
        return held.isUnitNeeded(unit, context) || named->isUnitNeeded(unit, context);
    }

    bool isUnitRangeNeeded(const n2io::UnitRangeQuery& range, const n2io::FilterContext* context) const override {
        return held.isUnitRangeNeeded(range, context) || named->isUnitRangeNeeded(range, context);
    }

    // Holding no Required type, it answers what `named` answers.
    bool holdsNone() const {
        return held.length == 0u;
    }

private:
    const n2io::ImageFilter* named;
    // A Required type is listed once, so the schema's length bounds them;
    // only the first `held.length` are written or read.
    n2io::UnitType types[impl::UnitPackLength<format::DNASchema::Units>::value];
    n2io::UnitTypeFilter held;
};

}  // namespace

Result Fragment::validate(ValidationTier tiers, const n2io::ImageFilter* filter) const {
    const auto* image = pImpl->image();
    const auto* base = image->get(0);
    const auto extent = image->size();
    // A streaming backing's live manifest is not wire-shaped (a Unit that
    // is not resident has no pointer, a resident one an offset of the
    // image's own): the n2io Header and IndexTable gates ran on the wire
    // manifest at load and have no subject here, the payload gates need
    // every checked Unit Ready, and the stored manifest hash is the wire
    // manifest's, which the live one equals only where the load dropped no
    // entry and every Unit is Ready: Hash checks the per-Unit hashes alone.
    const bool wireShaped = (image->traits() & n2io::traits::Reloadable) == 0u;
    const impl::FragmentScope scoped{*this, filter};
    // `kept` asks `scoped`, whose context wins.
    const filters::FragmentFilter kept{assetId(), fragmentId(), scoped.scope()};
    if (scoped.answersUnheld(*this)) {
        return Result{Status::UnitNotResident, 0u};
    }
    const n2io::ImageFilter* checked = &kept;
    const ResidentRequiredFilter resident{wireShaped ? nullptr : image, scoped.scope()};
    if (filter == nullptr) {
        checked = nullptr;
    } else if (!wireShaped) {
        // `entries` bounds the Units checked to the partition.
        checked = resident.holdsNone() ? scoped.scope() : &resident;
    }
    // An aggregate backing's sibling partitions are their own fragments' to
    // validate.
    const auto entries = n2io::validation::partitionOf(assetId(), fragmentId(), checked);
    N2IO_IGNORE_USELESS_CAST_PUSH
    if (wireShaped && any(tiers, ValidationTier::Header) &&
        !n2io::validation::isValidHeader<format::DNASchema>(base, static_cast<std::size_t>(extent))) {
        return Result{Status::InvalidHeader, 0u};
    }
    if (wireShaped && any(tiers, ValidationTier::IndexTable) &&
        !n2io::validation::isValidIndexTable(base, static_cast<std::size_t>(extent), static_cast<std::uint64_t>(extent))) {
        return Result{Status::CorruptManifest, 0u};
    }
    N2IO_IGNORE_USELESS_CAST_POP
    // A streaming manifest keeps its entries' type and version as loaded.
    if (any(tiers, ValidationTier::IndexTable)) {
        const Result selected = validateSelectedUnitVersions(*this, image);
        if (!selected) {
            return selected;
        }
    }
    if (!wireShaped &&
        any(tiers,
            ValidationTier::UnitLayout | ValidationTier::OrdinalCounters | ValidationTier::Hash | ValidationTier::Padding)) {
        // `entries` rebuilt, not passed: measured, passing it costs every
        // validate two instructions under gcc-11.
        if (!impl::holdsReadyUnits(image, n2io::validation::partitionOf(assetId(), fragmentId(), checked))) {
            return Result{Status::UnitNotResident, 0u};
        }
    }
    if (any(tiers, ValidationTier::UnitLayout)) {
        if (!n2io::validation::isValidUnitLayout<format::DNASchema>(image, entries)) {
            return Result{Status::CorruptUnit, 0u};
        }
        if (!hasValidOrdinalCounters(image, entries) || !hasValidNumLODs(image, entries)) {
            return Result{Status::CorruptUnit, 0u};
        }
    }
    if (any(tiers, ValidationTier::Padding) && !n2io::validation::isValidPadding<format::DNASchema>(image, entries)) {
        return Result{Status::PaddingNotZero, 0u};
    }
    if (any(tiers, ValidationTier::OrdinalCounters)) {
        const auto status = impl::validateOrdinalCounters<format::DNASchema>(image, assetId(), fragmentId(), scoped.scope());
        if (status != Status::Ok) {
            return Result{status, 0u};
        }
    }
    if (any(tiers, ValidationTier::Hash) &&
        !n2io::validation::isValidHash<format::DNASchema>(image,
                                                          wireShaped ? n2io::validation::HashPolicy::Full
                                                                     : n2io::validation::HashPolicy::Payloads,
                                                          entries)) {
        return Result{Status::CorruptManifest, 0u};
    }
    const auto payload = tiers & (ValidationTier::UnitLayout | ValidationTier::OrdinalCounters | ValidationTier::Padding);
    if (payload != ValidationTier::None) {
        const auto driven = driveExtensions(image, [payload, filter](ext::ExtensionDispatch& extension) {
            return extension.validate(payload, filter);
        });
        if (!driven) {
            return driven;
        }
    }
    return Result{Status::Ok, 0u};
}

bool Fragment::Impl::attachExtensionsOf(const Fragment& source, Fragment* target) {
    const auto carried = driveExtensions(source.pImpl->image(), [target](ext::ExtensionDispatch& extension) {
        auto owned = extension.over(target, target->pImpl->memRes);
        if (!owned) {
            return Result{Status::LoadFailed, 0u};
        }
        target->pImpl->image()->installSchemaDispatch(owned.get());
        target->pImpl->attached.push_back(Attachment{std::move(owned), 0u, true});
        return Result{Status::Ok, 0u};
    });
    return static_cast<bool>(carried);
}

Fragment* Fragment::Impl::viewOf(const Fragment& source, MemoryResource* memRes_) {
    const n2io::ResidentImage* viewed = source.pImpl->image();
    assert(n2io::impl::immutable(viewed) && "a view over bytes its backing may move or drop");
    auto view = makeScoped<Fragment>(memRes_);
    N2IO_IGNORE_USELESS_CAST_PUSH
    view->pImpl->load(viewed->databaseId(),
                      viewed->assetId(),
                      viewed->fragmentId(),
                      viewed->get(0),
                      static_cast<std::size_t>(viewed->size()));
    N2IO_IGNORE_USELESS_CAST_POP
    if (!attachExtensionsOf(source, view.get())) {
        return nullptr;
    }
    return view.release();
}

Fragment* Fragment::create(const Fragment& source, MemoryResource* memRes) {
    auto bytes = makeScoped<MemoryStream>(memRes);
    if (source.save(bytes.get(), SavePolicy::Verbatim).status != Status::Ok) {
        return nullptr;
    }
    bytes->seek(0);
    auto copy = makeScoped<Fragment>(memRes);
    if (!copy->load(bytes.get()).supported()) {
        return nullptr;
    }
    if (!Impl::attachExtensionsOf(source, copy.get())) {
        return nullptr;
    }
    return copy.release();
}

Result Fragment::remap(n2io::DatabaseId newDatabaseId, n2io::AssetId newAssetId, n2io::FragmentId newFragmentId) {
    if ((pImpl->image()->traits() & n2io::traits::Mutable) == 0u) {
        return Result{Status::RemapFailed, 0u};
    }
    auto* image = pImpl->image();
    if (pImpl->held && newDatabaseId != image->databaseId()) {
        return Result{Status::RemapFailed, 0u};
    }
    const bool extended = pImpl->hasExtensions();
    const auto undeclared = impl::undeclaredUnits<format::DNASchema>(*this, nullptr, impl::Pass::Base);
    if (undeclared.numRefused != 0u) {
        return Result{Status::UnknownUnit, undeclared.numRefused};
    }
    // Stored ids carry the whole triple (PersistentId::databaseId), so only
    // the identity remap, under which every own id trivially carries the
    // target, is exempt; it changes no identity, so it evicts nothing.
    const bool sameTriple =
        newDatabaseId == image->databaseId() && newAssetId == image->assetId() && newFragmentId == image->fragmentId();
    const bool evicts = !sameTriple && impl::holdsUndeclaredDerivedUnit(*this);
    if (!sameTriple) {
        const auto status = impl::validateIdentityCarry<format::DNASchema>(image,
                                                                           assetId(),
                                                                           fragmentId(),
                                                                           newDatabaseId,
                                                                           newAssetId,
                                                                           newFragmentId);
        if (status != Status::Ok) {
            return Result{status, 0u};
        }
    }
    // The checkpoint captures bytes AND the identity caches: the base pass
    // stamps the caches to the new triple, and a byte-only restore would
    // silently diverge them. A refused attached extension - its own carry
    // gate or n2io's - restores, and behind an eviction any refusal does.
    Impl::Checkpoint checkpoint{PolyAllocator<char>{pImpl->memRes}};
    if (extended || evicts) {
        checkpoint.capture(image);
    }
    if (evicts) {
        const n2io::UnitFlagsFilter derived{n2io::flags::Derived, n2io::flags::None};
        N2IO_UNUSED(impl::evictPartitionUnits(image, &derived));
        image = pImpl->image();
    }

    // Captured BEFORE the base pass: every attached extension rewrites its own
    // units' ids from the true old triple.
    const auto oldDatabaseId = image->databaseId();
    const auto oldAssetId = image->assetId();
    const auto oldFragmentId = image->fragmentId();

    const auto base =
        n2io::remap<format::DNASchema>(image, newDatabaseId, newAssetId, newFragmentId, PolyAllocator<char>{pImpl->memRes});
    if (base.status != n2io::RemapStatus::Remapped) {
        if (evicts) {
            checkpoint.restore(image);
        }
        return Result{Status::RemapFailed, 0u};
    }
    auto total = base.rewritten;
    const auto driven = driveExtensions(image, [&](ext::ExtensionDispatch& extension) {
        const auto result = extension.remap(oldDatabaseId, oldAssetId, oldFragmentId, newDatabaseId, newAssetId, newFragmentId);
        if (result) {
            total += result.data;
        }
        return result;
    });
    if (!driven) {
        checkpoint.restore(image);
        return driven;
    }
    return Result{Status::Ok, total};
}

}  // namespace dna3
