#ifndef SORBET_CORE_NAME_SUBSTITUTION_H
#define SORBET_CORE_NAME_SUBSTITUTION_H

#include "absl/types/span.h"
#include "common/common.h"
#include "core/FileHash.h"
#include "core/NameRef.h"
#include "core/SymbolRef.h"
#include <vector>

namespace sorbet::core {
class GlobalState;

class PendingSubstitution;

/**
 * With the ast::substitute pass, NameSubstitution makes it possible to rewrite ASTs from one GlobalState into ASTs
 * from a second GlobalState.
 *
 * The constructor builds up a lookup table from every NameRef in `from` to an equivalent NameRef in `to`, inserting new
 * names into `to` where needed. Then, that table can be used to rewrite multiple ASTs from `from`.
 */
class NameSubstitution final {
    friend class PendingSubstitution;
    
public:
    NameSubstitution(const GlobalState &from, GlobalState &to);

    // Look up names without changing either table. Join all lookups before inserting missing names into to.
    static PendingSubstitution lookupExisting(const GlobalState &from, const GlobalState &to);

    NameRef substitute(NameRef from) const {
        from.sanityCheckSubstitution(*this);
        switch (from.kind()) {
            case NameKind::UTF8:
                ENFORCE(from.utf8Index() < utf8NameSubstitution.size(),
                        "utf8 name substitution index out of bounds, got {} where substitution size is {}",
                        std::to_string(from.rawId()), std::to_string(utf8NameSubstitution.size()));
                return utf8NameSubstitution[from.utf8Index()];
            case NameKind::CONSTANT:
                ENFORCE(from.constantIndex() < constantNameSubstitution.size(),
                        "constant name substitution index out of bounds, got {} where substitution size is {}",
                        std::to_string(from.rawId()), std::to_string(constantNameSubstitution.size()));
                return constantNameSubstitution[from.constantIndex()];
            case NameKind::UNIQUE:
                ENFORCE(from.uniqueIndex() < uniqueNameSubstitution.size(),
                        "unique name substitution index out of bounds, got {} where substitution size is {}",
                        std::to_string(from.rawId()), std::to_string(uniqueNameSubstitution.size()));
                return uniqueNameSubstitution[from.uniqueIndex()];
        }
    }

    NameRef substituteSymbolName(NameRef from) const {
        return substitute(from);
    }

    NameRef substituteSend(NameRef from) const {
        return substitute(from);
    }

private:
    friend NameRefDebugCheck;

    std::vector<NameRef> utf8NameSubstitution;
    std::vector<NameRef> constantNameSubstitution;
    std::vector<NameRef> uniqueNameSubstitution;

    int toNameTableId;

    explicit NameSubstitution(int toNameTableId) : toNameTableId(toNameTableId) {}

    template <class Utf8, class Constant, class Unique>
    void mapNames(const GlobalState &from, Utf8 utf8, Constant constant, Unique unique);
    void insertMissing(const GlobalState &from, GlobalState &to, absl::Span<const NameRef> missing);
    void mergeExtensions(const GlobalState &from, GlobalState &to);
};

class PendingSubstitution final {
    friend class NameSubstitution;

    NameSubstitution substitution;
    std::reference_wrapper<const GlobalState> from;
    std::vector<NameRef> missing;

    PendingSubstitution(const GlobalState &from, int toNameTableId) : substitution(toNameTableId), from(from) {}

public:
    // The source state must still be alive. Only unresolved names are visited here.
    NameSubstitution finish(GlobalState &to) &&;
};

/**
 * NameSubstitution, but lazily populates `nameSubstitution` _and_ builds up a UsageHash for the file.
 * Used in the hashing package as a part of the AST hashing process, which rewrites ASTs from the main GlobalState into
 * ASTs for new and empty GlobalStates.
 *
 * Unlike the NameSubstitution case, LazyNameSubstitution is intended to be used for rewriting a single AST. Hence,
 * the `nameSubstitution` map is sparse and built up lazily, since a single AST will only reference a small subset of
 * names in GlobalState.
 */
class LazyNameSubstitution final {
    const core::GlobalState &fromGS;
    core::GlobalState &toGS;

    UnorderedMap<core::NameRef, core::NameRef> nameSubstitution;
    core::UsageHash acc;

    NameRef defineName(NameRef from);

public:
    LazyNameSubstitution(const GlobalState &fromGS, GlobalState &toGS);
    ~LazyNameSubstitution() = default;

    NameRef substitute(NameRef from) {
        if (&fromGS == &toGS) {
            return from;
        }

        auto it = nameSubstitution.find(from);
        if (it == nameSubstitution.end()) {
            return defineName(from);
        }
        return it->second;
    }

    NameRef substituteSymbolName(NameRef from) {
        acc.nameHashes.emplace_back(fromGS, from);
        return substitute(from);
    }

    core::UsageHash getAllNames();
};

} // namespace sorbet::core

#endif
