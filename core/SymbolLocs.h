#ifndef SORBET_CORE_SYMBOLLOCS_H
#define SORBET_CORE_SYMBOLLOCS_H

#include "core/Loc.h"
#include <algorithm>

namespace sorbet::core {

// Locations where a symbol is defined, with its canonical location last.
class SymbolLocs final {
    InlinedVector<Loc, 2> entries;

    friend class ClassOrModule;
    friend class serialize::SerializerImpl;

    void addLocDirectly(Loc loc) {
        entries.emplace_back(loc);
    }
    void clear() {
        entries.clear();
    }

    void addLoc(const GlobalState &gs, Loc loc, bool newLocDefinesBehavior, bool canonicalLocDefinesBehavior);

public:
    Loc loc() const {
        return entries.empty() ? Loc::none() : entries.back();
    }
    absl::Span<const Loc> locs() const {
        return entries;
    }

    void addLoc(const GlobalState &gs, Loc loc);
    void removeLocsForFile(FileRef file);

    template <class Pred> void removeLocsIf(Pred pred) {
        entries.erase(std::remove_if(entries.begin(), entries.end(), pred), entries.end());
    }
};

} // namespace sorbet::core

#endif // SORBET_CORE_SYMBOLLOCS_H
