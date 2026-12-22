// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#include <dna3tools/Report.h>

#include <arrayview/ArrayView.h>

#include <pma/MemoryResource.h>
#include <pma/PolyAllocator.h>
#include <pma/TypeDefs.h>

#include <n2io/Macros.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3tools {

struct Report::Impl {
    pma::MemoryResource* memRes;
    pma::Vector<Code> codes;
    // One block per entry, a NUL behind its text: growing the list moves
    // the blocks' owners, never the blocks, so a view handed out stays.
    pma::Vector<pma::Vector<char>> texts;

    explicit Impl(pma::MemoryResource* memRes_) :
        memRes{memRes_},
        codes{pma::PolyAllocator<Code>{memRes_}},
        texts{pma::PolyAllocator<pma::Vector<char>>{memRes_}} {
    }
};

// What the library alone does with a report, behind its public interface.
struct ReportAccess {
    // Withdraws the entries from `length` on: a refusing call takes back
    // what it recorded. The views handed out for them end with them.
    static void withdrawFrom(Report& report, std::size_t length) {
        auto& impl = *report.pImpl;
        if (length < impl.codes.size()) {
            impl.codes.resize(length);
            impl.texts.erase(impl.texts.begin() + static_cast<std::ptrdiff_t>(length), impl.texts.end());
        }
    }

    // Withdraws the entries from `length` on but those of `kept`, in their
    // order: a refusal that names its findings keeps them.
    static void withdrawFrom(Report& report, std::size_t length, Report::Code kept) {
        auto& impl = *report.pImpl;
        std::size_t to = length;
        for (std::size_t from = length; from < impl.codes.size(); ++from) {
            if (impl.codes[from] != kept) {
                continue;
            }
            // A self-move empties the text.
            if (to != from) {
                impl.codes[to] = impl.codes[from];
                impl.texts[to] = std::move(impl.texts[from]);
            }
            ++to;
        }
        withdrawFrom(report, to);
    }

    static pma::MemoryResource* memoryResource(const Report& report) {
        return report.pImpl->memRes;
    }
};

// add() takes a view; these take the strings the converters compose.
inline void addNote(Report& report, Report::Code code, const char* note) {
    report.add(code, av::ConstArrayView<char>{note, std::strlen(note)});
}

inline void addNote(Report& report, Report::Code code, const pma::String<char>& note) {
    report.add(code, av::ConstArrayView<char>{note.data(), note.size()});
}

namespace impl {

// The %.*s precision a name of `length` bytes prints at, at most `Width`:
// a length-prefixed name ends at no NUL, so the precision is its one bound,
// and a length cast to int past INT_MAX can turn negative, which reads to a
// NUL.
template<std::size_t Width>
int printedLength(std::uint64_t length) {
    static_assert(Width <= static_cast<std::size_t>(INT_MAX), "a precision is an int");
    return static_cast<int>(length < Width ? length : Width);
}

}  // namespace impl

}  // namespace dna3tools
