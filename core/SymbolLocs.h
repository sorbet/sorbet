#ifndef SORBET_CORE_SYMBOLLOCS_H
#define SORBET_CORE_SYMBOLLOCS_H

#include "core/Loc.h"
#include <algorithm>
#include <type_traits>
#include <utility>
#include <vector>

namespace sorbet::core {

// Locations where a symbol is defined, with its canonical location last.
class SymbolLocs final {
    // On Stripe's codebase, ~98% of symbols have 0 or 1 loc.  Two locs take
    // the next 1%, and then we have a scattering of cases for the long tail.
    //
    // We used to use an InlinedVector<Loc, 2> for the storage here, but that
    // was 32 bytes, which is expensive for the common case.  We could knock
    // that down to InlinedVector<Loc, 1>, but that's still 24 bytes.
    //
    // We can do better by having the 0/1 loc case inline and relegating the
    // other cases to a heap-allocated buffer.  The 2% of cases take slightly
    // more memory, but that's more than paid back by the 98% of cases only
    // taking 16 bytes in every symbol.

    // It would be nice if we could define this as:
    //
    // struct Storage {
    //     Kind kind;
    //     union {
    //         Loc loc;
    //         std::vector<Loc> *vec>;
    //     } u;
    // };
    //
    // Unfortunately the union would have 8-byte alignment due to the pointer,
    // and since Loc is 12 bytes, that would make the entire structure 24 bytes.
    //
    // So we define things this way, with two structures that share a common
    // prefix; C++ aliasing rules explicitly allow you to read the common prefix
    // out of the union no matter which structure type is "active" in the union.

    enum class Kind : uint32_t { Empty, One, Many };
    struct Inline {
        Kind kind;
        Loc loc;
    };
    struct Heap {
        Kind kind;
        std::vector<Loc> *vec;
    };
    static_assert(std::is_standard_layout_v<Inline> && std::is_standard_layout_v<Heap>);

    union Storage {
        Inline one;
        Heap many;
        Storage() noexcept : one{Kind::Empty, Loc::none()} {}
        explicit Storage(Loc loc) noexcept : one{Kind::One, loc} {}
        explicit Storage(std::vector<Loc> *vec) noexcept : many{Kind::Many, vec} {}
        Kind kind() const noexcept {
            return one.kind;
        }
    };
    static_assert(std::is_trivially_copyable_v<Storage>);
    Storage storage;

    friend class ClassOrModule;
    friend class serialize::SerializerImpl;

    absl::Span<Loc> locs() {
        if (storage.kind() == Kind::Many) {
            return absl::MakeSpan(*storage.many.vec);
        }
        return {&storage.one.loc, static_cast<size_t>(storage.kind() == Kind::One)};
    }
    void insert(size_t index, Loc loc);
    void truncate(size_t size);

    void addLocDirectly(Loc loc) {
        insert(locs().size(), loc);
    }
    void clear() {
        *this = SymbolLocs{};
    }

    // If `newLocDefinesBehavior` and `loc` isn't in an RBI file, `loc` always becomes the canonical loc (the last one
    // in `locs()`), and only another such loc can replace it.
    void addLoc(const GlobalState &gs, Loc loc, bool newLocDefinesBehavior, bool canonicalLocDefinesBehavior);

public:
    SymbolLocs() = default;
    SymbolLocs(const SymbolLocs &other);
    SymbolLocs &operator=(const SymbolLocs &other);
    SymbolLocs(SymbolLocs &&other) noexcept : storage(std::exchange(other.storage, Storage{})) {}
    SymbolLocs &operator=(SymbolLocs &&other) noexcept {
        std::swap(storage, other.storage);
        return *this;
    }
    ~SymbolLocs() {
        if (storage.kind() == Kind::Many) {
            delete storage.many.vec;
        }
    }

    Loc loc() const {
        const auto entries = locs();
        return entries.empty() ? Loc::none() : entries.back();
    }
    absl::Span<const Loc> locs() const {
        if (storage.kind() == Kind::Many) {
            return *storage.many.vec;
        }
        return {&storage.one.loc, static_cast<size_t>(storage.kind() == Kind::One)};
    }

    void addLoc(const GlobalState &gs, Loc loc);
    void removeLocsForFile(FileRef file);

    template <class Predicate> void removeLocsIf(Predicate pred) {
        auto span = locs();
        auto end = std::remove_if(span.begin(), span.end(), pred);
        if (end != span.end()) {
            truncate(end - span.begin());
        }
    }
};
CheckSize(SymbolLocs, 16, 8);

} // namespace sorbet::core

#endif // SORBET_CORE_SYMBOLLOCS_H
