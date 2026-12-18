#include "core/SymbolLocs.h"
#include "core/GlobalState.h"

namespace sorbet::core {

void SymbolLocs::addLoc(const GlobalState &gs, Loc loc) {
    addLoc(gs, loc, /* newLocDefinesBehavior */ false, /* canonicalLocDefinesBehavior */ false);
}

void SymbolLocs::addLoc(const GlobalState &gs, Loc loc, bool newLocDefinesBehavior, bool canonicalLocDefinesBehavior) {
    if (!loc.file().exists()) {
        return;
    }

    for (auto it = entries.begin(); it != entries.end(); ++it) {
        if (it->file() == loc.file()) {
            *it = loc;
            if (newLocDefinesBehavior) {
                // This loc must be canonical since it defines behavior, so move it to the end (keeping the order of
                // the other locs).
                std::rotate(it, it + 1, entries.end());
            }
            return;
        }
    }

    if (entries.empty()) {
        entries.emplace_back(loc);
    } else if ((loc.file().data(gs).sourceType == core::File::Type::Normal && !loc.file().data(gs).isRBI()) ||
               newLocDefinesBehavior) {
        const auto mainLoc = this->loc();
        const auto newLocIsStricter =
            mainLoc.exists() && loc.file().data(gs).strictLevel >= mainLoc.file().data(gs).strictLevel;
        // A loc that defines behavior always becomes canonical. Otherwise, a stricter loc does, unless the canonical
        // loc defines behavior.
        const auto replaceCanonical = newLocDefinesBehavior || (!canonicalLocDefinesBehavior && newLocIsStricter);
        if (replaceCanonical) {
            entries.emplace_back(loc);
        } else {
            entries.insert(entries.begin(), loc);
        }
    } else {
        // This is an RBI file; continue to use existing loc as the canonical loc.
        // Insert just before end.
        entries.insert(entries.end() - 1, loc);
    }
}

void SymbolLocs::removeLocsForFile(FileRef file) {
    removeLocsIf([file](Loc loc) { return loc.file() == file; });
}

} // namespace sorbet::core
