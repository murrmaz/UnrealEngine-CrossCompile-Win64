// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#include <dna3tools/Report.h>

#include "dna3tools/ReportAccess.h"

#include <n2io/Macros.h>
#include <n2io/TypeDefs.h>
#include <pma/PolyAllocator.h>
#include <pma/TypeDefs.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3tools {
namespace impl {

// A listing as "0 1 2" into `text`; one the text cannot hold ends at a whole
// index, with " .." for the rest.
inline void listingText(const pma::Vector<n2io::UnitId>& lods, char (&text)[64]) {
    const char rest[] = " ..";
    char index[16];
    const auto indexText = [&lods, &index](std::size_t i) -> std::size_t {
        const int n = std::snprintf(index, sizeof(index), "%s%u", i == 0u ? "" : " ", static_cast<unsigned>(lods[i]));
        return static_cast<std::size_t>(n < 0 ? 0 : n);
    };
    std::size_t whole = 0;
    for (std::size_t i = 0; i < lods.size(); ++i) {
        whole += indexText(i);
    }
    // A listing that is cut keeps room for the mark behind every index.
    const std::size_t room = whole < sizeof(text) ? 0u : sizeof(rest) - 1u;
    std::size_t at = 0;
    text[0] = '\0';
    for (std::size_t i = 0; i < lods.size(); ++i) {
        const std::size_t length = indexText(i);
        if (at + length + room >= sizeof(text)) {
            std::memcpy(text + at, rest, sizeof(rest));
            return;
        }
        std::memcpy(text + at, index, length + 1u);
        at += length;
    }
}

// A format's index of an object that is no part of an entry.
constexpr std::uint32_t kNoIndex = 0xFFFFFFFFu;

// A format states an object's LODs twice: in its listing and in what names
// the object or what the object names. The objects of one kind that one
// such statement leaves listed short, tallied for the one entry that names
// them. `TListed` is the format's listing of the kind: `Object` is what a
// statement names an object by, `shortAt(object, lod)` gives the format's
// index of an object a statement at `lod` leaves listed short, kNoIndex for
// one that is no part of the entry, and `listingOf(index)` its listing.
template<class TListed>
class ListedShort {
public:
    ListedShort(TListed* listed, const pma::PolyAllocator<char>& alloc) :
        listed_{listed},
        held_{pma::PolyAllocator<Held>{alloc}} {
    }

    // Tallies a statement at `lod`, a LOD of the axis, about `object`;
    // false for one that is no part of the entry.
    bool add(typename TListed::Object object, std::uint32_t lod) {
        const std::uint32_t index = listed_->shortAt(object, lod);
        if (index == kNoIndex) {
            return false;
        }
        auto at = std::lower_bound(held_.begin(), held_.end(), index, [](const Held& held, std::uint32_t before) {
            return held.index < before;
        });
        if (at == held_.end() || at->index != index) {
            at = held_.insert(at, Held{index, lod});
        }
        at->reach = std::max(at->reach, lod);
        return true;
    }

    // The format's index of the first tallied object, the one the entry
    // names; kNoIndex with none tallied.
    std::uint32_t first() const {
        return held_.empty() ? kNoIndex : held_.front().index;
    }

    // The one entry of `code` for the tallied objects, none tallied
    // recording nothing: `lead` names the subject and the source ("joints:
    // malformed DNA"), `naming` opens the statement with what names the
    // objects ("3 joint group row(s) name ", empty where the objects' own
    // statement is the subject), each an `object` ("joint") `nameOf` names
    // by the format's index, `claim` says what the statement leaves them
    // ("not active at their LOD"), `reach` what it does of the first object
    // at the lowest-detail LOD tallied for it ("its rows computed down
    // to"), `outcome` what the import makes of the two statements ("both
    // kept as stated"), and `judge` names what reports them on the
    // converted image, null where nothing does.
    template<class TNameOf>
    void reportTallied(Report& report,
                       Report::Code code,
                       const char* lead,
                       const char* naming,
                       const char* object,
                       const char* claim,
                       const char* reach,
                       const char* outcome,
                       const char* judge,
                       TNameOf nameOf) const {
        if (held_.empty()) {
            return;
        }
        const Held& named = held_.front();
        char listed[64];
        listingText(listed_->listingOf(named.index), listed);
        const auto name = nameOf(static_cast<std::uint16_t>(named.index));
        char note[512];
        std::snprintf(note,
                      sizeof(note),
                      "%s - %s%s(s) %u..%u (%zu) %s: %s %u (%.*s) is listed at LODs [%s], %s LOD %u; %s%s%s",
                      lead,
                      naming,
                      object,
                      static_cast<unsigned>(named.index),
                      static_cast<unsigned>(held_.back().index),
                      held_.size(),
                      claim,
                      object,
                      static_cast<unsigned>(named.index),
                      impl::printedLength<64>(name.size()),
                      name.data() != nullptr ? name.data() : "",
                      listed,
                      reach,
                      static_cast<unsigned>(named.reach),
                      outcome,
                      judge != nullptr ? " - " : "",
                      judge != nullptr ? judge : "");
        addNote(report, code, note);
    }

private:
    // By the format's index, ascending: an object and the lowest-detail
    // LOD a tallied statement names for it.
    struct Held {
        std::uint32_t index;
        std::uint32_t reach;
    };

    TListed* listed_;
    pma::Vector<Held> held_;
};

// The indices of one kind one entry names (those a conversion drops, for
// a Loss entry): how many, the lowest and the highest.
struct DroppedIndices {
    std::size_t numIndices = 0;
    std::size_t first = 0;
    std::size_t last = 0;

    void add(std::size_t index) {
        if (numIndices == 0u || index < first) {
            first = index;
        }
        if (numIndices == 0u || index > last) {
            last = index;
        }
        ++numIndices;
    }
};

// What the members a reportUnresolvedMembers entry of `code` drops do.
inline const char* unresolvedMembersClaim(Report::Code code) {
    if (code == Report::Code::ReferencesNameNoExportedObject) {
        return "name no object the export numbers";
    }
    if (code == Report::Code::RBFPoseOutputsNameNoRBFControl) {
        return "name no RBF control";
    }
    if (code == Report::Code::MLScatterOutputsNameNoMLControl) {
        return "name no ML control";
    }
    return "resolve to no object the rig carries";
}

// The one Loss entry for the `members` (a plural noun, e.g. "output
// joints") of `subject` (e.g. "twist 0") that leave the conversion, `with`
// naming what leaves beside them ("" or " with their weights"): under
// MembersResolveToNoRigObject members that resolve to no object the rig
// carries, under ReferencesNameNoExportedObject members of a written unit
// naming an object the export's list does not number - the written output
// holds no index outside its list - and under RBFPoseOutputsNameNoRBFControl
// and MLScatterOutputsNameNoMLControl a pose's or a scatter's outputs naming
// a control of another kind than the one it writes. None dropped records
// nothing, and a caller formats its subject only then.
inline void reportUnresolvedMembers(Report& report,
                                    const char* subject,
                                    const char* members,
                                    const DroppedIndices& dropped,
                                    const char* with,
                                    Report::Code code = Report::Code::MembersResolveToNoRigObject) {
    if (dropped.numIndices == 0u) {
        return;
    }
    char note[256];
    std::snprintf(note,
                  sizeof(note),
                  "%s: %s %zu..%zu %s (%zu); dropped%s",
                  subject,
                  members,
                  dropped.first,
                  dropped.last,
                  unresolvedMembersClaim(code),
                  dropped.numIndices,
                  with);
    addNote(report, code, note);
}

// The same for the subject "<kind> <index>" (e.g. "rbfPose 3").
inline void reportUnresolvedMembers(Report& report,
                                    const char* kind,
                                    std::size_t index,
                                    const char* members,
                                    const DroppedIndices& dropped,
                                    const char* with,
                                    Report::Code code = Report::Code::MembersResolveToNoRigObject) {
    if (dropped.numIndices == 0u) {
        return;
    }
    char subject[48];
    std::snprintf(subject, sizeof(subject), "%s %zu", kind, index);
    reportUnresolvedMembers(report, subject, members, dropped, with, code);
}

}  // namespace impl
}  // namespace dna3tools
