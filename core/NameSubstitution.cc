#include "core/NameSubstitution.h"
#include "core/GlobalState.h"
#include "core/Names.h"
#include "core/Unfreeze.h"
using namespace std;
namespace sorbet::core {

template <class Utf8, class Constant, class Unique>
void NameSubstitution::mapNames(const GlobalState &from, Utf8 utf8, Constant constant, Unique unique) {
    const auto &names = *from.nameTable;
    utf8NameSubstitution.reserve(names.utf8Names.size());
    constantNameSubstitution.reserve(names.constantNames.size());
    uniqueNameSubstitution.reserve(names.uniqueNames.size());

    for (uint32_t i = 0; i < names.utf8Names.size(); ++i) {
        utf8NameSubstitution.emplace_back(utf8(i, names.utf8Names[i].utf8));
    }
    const auto appendConstant = [&] {
        const auto i = constantNameSubstitution.size();
        const auto original = substitute(names.constantNames[i].original);
        constantNameSubstitution.emplace_back(constant(i, original));
    };
    // Constants and unique names may wrap one another. Visit each dependency before its users.
    for (uint32_t i = 0; i < names.uniqueNames.size(); ++i) {
        const auto &name = names.uniqueNames[i];
        if (name.original.kind() == NameKind::CONSTANT) {
            while (name.original.constantIndex() >= constantNameSubstitution.size()) {
                appendConstant();
            }
        }
        uniqueNameSubstitution.emplace_back(unique(i, name, substitute(name.original)));
    }
    while (constantNameSubstitution.size() < names.constantNames.size()) {
        appendConstant();
    }
}

NameSubstitution::NameSubstitution(const GlobalState &from, GlobalState &to)
    : NameSubstitution(to.nameTable->nameTableId) {
    Timer timeit(to.tracer(), "NameSubstitution.new", from.creation);
    SLOW_DEBUG_ONLY(from.sanityCheck());
    {
        UnfreezeNameTable unfreezeNames(to);
        mapNames(
            from, [&](uint32_t, string_view name) { return to.enterNameUTF8(name); },
            [&](uint32_t, NameRef original) { return to.enterNameConstant(original); },
            [&](uint32_t, const UniqueName &name, NameRef original) {
                return to.freshNameUnique(name.uniqueNameKind, original, name.num);
            });
    }
    mergeExtensions(from, to);
}

NameSubstitution::Pending NameSubstitution::lookupExisting(const GlobalState &from, const GlobalState &to) {
    Timer timeit(to.tracer(), "NameSubstitution.lookupExisting", from.creation);
    SLOW_DEBUG_ONLY(from.sanityCheck());
    ENFORCE_NO_TIMER(to.nameTable->nameTableFrozen);
    Pending result(from, to.nameTable->nameTableId);
    const auto record = [&](NameKind kind, uint32_t index, NameRef resolved) {
        if (!resolved.exists()) {
            result.missing.emplace_back(from, kind, index);
        }
        return resolved;
    };
    result.substitution.mapNames(
        from, [&](uint32_t i, string_view name) { return record(NameKind::UTF8, i, to.lookupNameUTF8(name)); },
        [&](uint32_t i, NameRef original) {
            return record(NameKind::CONSTANT, i,
                          original.exists() ? to.lookupNameConstant(original) : NameRef::noName());
        },
        [&](uint32_t i, const UniqueName &name, NameRef original) {
            return record(NameKind::UNIQUE, i,
                          original.exists() ? to.lookupNameUnique(name.uniqueNameKind, original, name.num)
                                            : NameRef::noName());
        });
    prodCounterAdd("types.input.names.batch.visited", from.namesUsedTotal());
    prodCounterAdd("types.input.names.batch.unresolved", result.missing.size());
    return result;
}

NameSubstitution NameSubstitution::Pending::finish(GlobalState &to) && {
    substitution.insertMissing(*from, to, missing);
    substitution.mergeExtensions(*from, to);
    return std::move(substitution);
}

void NameSubstitution::insertMissing(const GlobalState &from, GlobalState &to, absl::Span<const NameRef> missing) {
    ENFORCE_NO_TIMER(to.nameTable->nameTableId == toNameTableId);
    if (missing.empty()) {
        return;
    }
    Timer timeit(to.tracer(), "NameSubstitution.insertMissing", from.creation);
    const auto before = to.namesUsedTotal();
    UnfreezeNameTable unfreezeNames(to);
    const auto &names = *from.nameTable;
    // Missing entries are in dependency order. enterName also resolves a miss
    // that was just inserted from another worker's table.
    for (auto unresolved : missing) {
        switch (unresolved.kind()) {
            case NameKind::UTF8: {
                const auto i = unresolved.utf8Index();
                utf8NameSubstitution[i] = to.enterNameUTF8(names.utf8Names[i].utf8);
                break;
            }
            case NameKind::CONSTANT: {
                const auto i = unresolved.constantIndex();
                constantNameSubstitution[i] = to.enterNameConstant(substitute(names.constantNames[i].original));
                break;
            }
            case NameKind::UNIQUE: {
                const auto i = unresolved.uniqueIndex();
                const auto &name = names.uniqueNames[i];
                uniqueNameSubstitution[i] =
                    to.freshNameUnique(name.uniqueNameKind, substitute(name.original), name.num);
                break;
            }
        }
    }
    prodCounterAdd("types.input.names.batch.inserted", to.namesUsedTotal() - before);
}

void NameSubstitution::mergeExtensions(const GlobalState &from, GlobalState &to) {
    for (auto &extension : to.semanticExtensions) {
        extension->merge(from, to, *this);
    }

    SLOW_DEBUG_ONLY(to.sanityCheck());
}

LazyNameSubstitution::LazyNameSubstitution(const GlobalState &fromGS, GlobalState &toGS) : fromGS(fromGS), toGS(toGS) {
    // Pre-define an entry for the empty name.
    nameSubstitution[core::NameRef()] = core::NameRef();
};

NameRef LazyNameSubstitution::defineName(NameRef from) {
    ENFORCE_NO_TIMER(&fromGS != &toGS);

    NameRef to;
    switch (from.kind()) {
        case NameKind::UNIQUE: {
            auto unique = from.dataUnique(fromGS);
            to = this->toGS.freshNameUnique(unique->uniqueNameKind, substitute(unique->original), unique->num);
            break;
        }
        case NameKind::UTF8: {
            auto utf8 = from.dataUtf8(fromGS);
            to = this->toGS.enterNameUTF8(utf8->utf8);
            break;
        }
        case NameKind::CONSTANT: {
            auto constant = from.dataCnst(fromGS);
            to = this->toGS.enterNameConstant(substitute(constant->original));
            break;
        }
    }
    nameSubstitution[from] = to;
    return to;
}

core::UsageHash LazyNameSubstitution::getAllNames() {
    core::WithoutUniqueNameHash::sortAndDedupe(acc.nameHashes);
    return move(acc);
}
} // namespace sorbet::core
