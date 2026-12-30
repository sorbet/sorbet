#include "core/SymbolLocs.h"
#include "core/GlobalState.h"

using namespace std;

namespace sorbet::core {

SymbolLocs::SymbolLocs(const SymbolLocs &other)
    : storage(other.storage.kind() == Kind::Many ? Storage(new vector<Loc>(*other.storage.many.vec)) : other.storage) {}

SymbolLocs &SymbolLocs::operator=(const SymbolLocs &other) {
    if (this == &other) {
        return *this;
    }
    if (storage.kind() == Kind::Many && other.storage.kind() == Kind::Many) {
        *storage.many.vec = *other.storage.many.vec;
    } else {
        *this = SymbolLocs(other);
    }
    return *this;
}

void SymbolLocs::insert(size_t index, Loc loc) {
    ENFORCE(index <= locs().size());
    switch (storage.kind()) {
        case Kind::Empty:
            storage = Storage(loc);
            break;
        case Kind::One: {
            auto old = storage.one.loc;
            Loc a[2] = {loc, old};
            if (index == 1) {
                std::swap(a[0], a[1]);
            }
            storage = Storage(new vector(begin(a), end(a)));
            break;
        }
        case Kind::Many: {
            auto &vec = *storage.many.vec;
            vec.insert(vec.begin() + index, loc);
            break;
        }
    }
}

void SymbolLocs::truncate(size_t size) {
    ENFORCE(size < locs().size());
    if (size == 0) {
        clear();
        return;
    }
    // If we get here, our storage must be vector-shaped; if was inline, then
    // we would have hit the ENFORCE above.
    ENFORCE(storage.kind() == Kind::Many);
    auto &vec = *storage.many.vec;
    if (size == 1) {
        auto one = vec.front();
        delete storage.many.vec;
        storage = Storage(one);
    } else {
        vec.erase(vec.begin() + size, vec.end());
    }
}

void SymbolLocs::addLoc(const GlobalState &gs, Loc loc) {
    addLoc(gs, loc, /* newLocDefinesBehavior */ false, /* canonicalLocDefinesBehavior */ false);
}

void SymbolLocs::addLoc(const GlobalState &gs, Loc loc, bool newLocDefinesBehavior, bool canonicalLocDefinesBehavior) {
    if (!loc.file().exists()) {
        return;
    }

    // RBI files are never loaded, so behavior in one doesn't make it the definition that has to be loaded to complete
    // the constant, and doesn't let its loc override the RBI rule below.
    newLocDefinesBehavior = newLocDefinesBehavior && !loc.file().data(gs).isRBI();

    auto entries = locs();
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        if (it->file() == loc.file()) {
            *it = loc;
            if (newLocDefinesBehavior) {
                // This loc must be canonical since it defines behavior, so move it to the end (keeping the order of
                // the other locs).
                rotate(it, it + 1, entries.end());
            }
            return;
        }
    }

    if (entries.empty()) {
        addLocDirectly(loc);
    } else if ((loc.file().data(gs).sourceType == core::File::Type::Normal && !loc.file().data(gs).isRBI()) ||
               newLocDefinesBehavior) {
        const auto mainLoc = this->loc();
        const auto newLocIsStricter =
            mainLoc.exists() && loc.file().data(gs).strictLevel >= mainLoc.file().data(gs).strictLevel;
        // A loc that defines behavior always becomes canonical. Otherwise, a stricter loc does, unless the canonical
        // loc defines behavior.
        const auto replaceCanonical = newLocDefinesBehavior || (!canonicalLocDefinesBehavior && newLocIsStricter);
        if (replaceCanonical) {
            addLocDirectly(loc);
        } else {
            insert(0, loc);
        }
    } else {
        // This is an RBI file; continue to use existing loc as the canonical loc.
        // Insert just before end.
        insert(entries.size() - 1, loc);
    }
}

void SymbolLocs::removeLocsForFile(FileRef file) {
    removeLocsIf([file](Loc loc) { return loc.file() == file; });
}

} // namespace sorbet::core
