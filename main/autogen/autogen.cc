#include "main/autogen/autogen.h"
#include "absl/algorithm/container.h"
#include "ast/BehaviorHelpers.h"
#include "ast/Helpers.h"
#include "ast/ast.h"
#include "ast/treemap/treemap.h"
#include "common/common.h"
#include "common/os/os.h"
#include "common/strings/formatting.h"
#include "main/autogen/crc_builder.h"

using namespace std;
namespace sorbet::autogen {

namespace {

// Whether `klass` has a superclass, or an `include` or `extend`, that resolved to a constant.
// Autogen counts these as defining behavior, on top of `ClassDef::Flags::definesBehavior`, which
// only looks at the body.
// TODO(jez) This is one of two old notions of "behavior" that were autogen-specific, not computed
// by namer. (The other is that constant assignments always define behavior; see
// `postTransformAssign`.) We should unify them by making namer match autogen, which is where
// behavior is most load-bearing, so that behavior everywhere includes what `hasResolvedAncestor`
// checks.
bool hasResolvedAncestor(const ast::ClassDef &klass) {
    auto isResolved = [](const ast::ExpressionPtr &ancestor) {
        auto cnst = ast::cast_tree<ast::ConstantLit>(ancestor);
        return cnst != nullptr && cnst->original() != nullptr;
    };
    return absl::c_any_of(klass.ancestors, isResolved) || absl::c_any_of(klass.singletonAncestors, isResolved);
}

} // namespace

// The `AutogenWalk` class converts the internal Sorbet representation (of symbols and constants and everything) into a
// simplified set of `ParsedFile`s which contain a set of `Definition`s and a set of `Reference`s.
class AutogenWalk {
    vector<Definition> defs;
    vector<Reference> refs;
    vector<core::NameRef> requireStatements;
    vector<vector<DefinitionRef>> nestings;

    struct NestingStackEntry {
        DefinitionRef ref;
        optional<uint32_t> nestingEntry;

        NestingStackEntry() = default;
        NestingStackEntry(DefinitionRef ref) : ref(ref) {}

        NestingStackEntry(NestingStackEntry &&) = default;
        NestingStackEntry &operator=(NestingStackEntry &&) = default;
    };

    vector<NestingStackEntry> nestingStack;

    UnorderedMap<const ast::ConstantLit *, ReferenceRef> refMap;

    UnorderedMap<pair<core::LocOffsets, core::SymbolRef>, ReferenceRef> refsByLoc;

    // Convert a symbol name into a fully qualified name
    vector<core::NameRef> symbolName(core::Context ctx, core::SymbolRef sym) {
        vector<core::NameRef> out;
        while (sym.exists() && sym != core::Symbols::root()) {
            out.emplace_back(sym.name(ctx));
            sym = sym.owner(ctx);
        }
        reverse(out.begin(), out.end());
        return out;
    }

    // Convert a constant literal into a fully qualified name
    vector<core::NameRef> constantName(core::Context ctx, const ast::ConstantLit &cnstRef) {
        struct Walker {
            core::Context ctx;
            AutogenWalk &autogen;
            vector<core::NameRef> names;

            bool onRoot(core::LocOffsets, core::SymbolRef, bool) {
                return true;
            }

            bool onPart(core::LocOffsets, core::SymbolRef symbol, core::NameRef originalName, bool isOutermost) {
                // If any part of the constant literal scope is a class alias, the final name should be scoped
                // under the *dealiased* scope. This allows subconstants-of-aliases to be referenced
                // correctly -- otherwise, we'd have missing edges in our static analysis dependency graphs, which
                // drive pre-loading for our Ruby services at Stripe, and also have to jump hoops with complicated
                // heuristics in our package generation tooling to determine whether something was resolved via an
                // alias.
                if (!isOutermost && symbol.isStaticField(ctx) && symbol.asFieldRef().data(ctx)->isClassAlias()) {
                    auto resolvedScopeName = autogen.symbolName(ctx, symbol);

                    // append the name in reverse order to the hitherto-built name vector,
                    // then stop walking.
                    names.insert(names.end(), resolvedScopeName.rbegin(), resolvedScopeName.rend());
                    return false;
                }

                names.emplace_back(originalName);
                return true;
            }
        } walker{ctx, *this, {}};
        cnstRef.walkOriginalPath(walker);

        reverse(walker.names.begin(), walker.names.end());
        return move(walker.names);
    }

public:
    AutogenWalk() {
        auto &def = defs.emplace_back();
        def.id = 0;
        def.type = Definition::Type::Module;
        def.defines_behavior = false;
        def.is_empty = false;
        nestingStack.emplace_back(def.id);
    }

    void preTransformClassDef(core::Context ctx, const ast::ClassDef &original) {
        auto name = ast::cast_tree<ast::ConstantLit>(original.name);
        if (name == nullptr) {
            return;
        }
        // create a new `Definition`
        auto &def = defs.emplace_back();
        def.id = defs.size() - 1;

        // mark it as being either a `Class` or a `Module`
        if (original.flags.kind == ast::ClassDef::Kind::Class) {
            def.type = Definition::Type::Class;
        } else {
            def.type = Definition::Type::Module;
        }

        // is it (recursively) empty?
        def.is_empty =
            absl::c_all_of(original.rhs, [](auto &tree) { return sorbet::ast::BehaviorHelpers::checkEmptyDeep(tree); });

        // does it define behavior? It is impossible for .rbi files to define behavior.
        def.defines_behavior =
            !ctx.file.data(ctx).isRBI() && (original.flags.definesBehavior || hasResolvedAncestor(original));

        // TODO: ref.parent_of, def.parent_ref
        // TODO: expression_range

        // we're 'pre-traversing' the constant literal here (instead of waiting for the walk to get to it naturally)
        // which means that we'll have entered in a `Reference` for it already.
        ast::ConstTreeWalk::apply(ctx, *this, original.name);
        // ...find the reference we just created for it
        auto it = refMap.find(name);
        ENFORCE(it != refMap.end());
        // ...so we can use that reference as the 'defining reference'
        def.defining_ref = it->second;
        // ...we also grab the symbol reference of the defining reference
        def.sym = refs[it->second.id()].sym;
        // update that reference with the relevant metadata so we know 1. it's the defining ref and 2. it encompasses
        // the entire class, not just the constant name
        refs[it->second.id()].is_defining_ref = true;
        refs[it->second.id()].definitionLoc = original.loc;

        // if this is a class, then the first ancestor is the parent class
        if (original.flags.kind == ast::ClassDef::Kind::Class && !original.ancestors.empty()) {
            // we need to do name resolution for that class "outside" of the class body, so handle this before we've
            // modified the current scoping
            ast::ConstTreeWalk::apply(ctx, *this, original.ancestors.front());
            auto parent = ast::cast_tree<ast::ConstantLit>(original.ancestors.front());
            if (parent != nullptr) {
                auto it = refMap.find(parent);
                if (it != refMap.end()) {
                    refs[it->second.id()].parentKind = ClassKind::Class;
                }
            }
        }

        // Mixins also appear naturally in the class body as arguments to `include` or `extend`. Let the normal tree
        // walk find those references with the right scope.
        nestingStack.emplace_back(def.id);
    }

    void postTransformClassDef(core::Context ctx, const ast::ClassDef &original) {
        if (!ast::isa_tree<ast::ConstantLit>(original.name)) {
            // if the name of the class wasn't a constant, then we didn't run the `preTransformClassDef` step anyway, so
            // just skip it
            return;
        }

        auto &def = defs[nestingStack.back().ref.id()];
        for (auto &ancst : original.ancestors) {
            auto cnst = ast::cast_tree<ast::ConstantLit>(ancst);
            if (cnst == nullptr || cnst->original() == nullptr) {
                continue;
            }

            auto it = refsByLoc.find(make_pair(cnst->loc(), cnst->symbol()));
            if (it == refsByLoc.end()) {
                continue;
            }
            if (original.flags.kind == ast::ClassDef::Kind::Class && &ancst == &original.ancestors.front()) {
                def.parent_ref = it->second;
            }
            refs[it->second.id()].parent_of = def.id;
        }

        nestingStack.pop_back();
    }

    // `true` if the constant is fully qualified and can be traced back to the root scope, `false` otherwise
    bool isCBaseConstant(const ast::ConstantLit &cnstRef) {
        struct Walker {
            bool onRoot(core::LocOffsets, core::SymbolRef symbol, bool isConstant) {
                return isConstant && symbol == core::Symbols::root();
            }

            bool onPart(core::LocOffsets, core::SymbolRef, core::NameRef, bool) {
                return true;
            }
        };
        return cnstRef.walkOriginalPath(Walker{});
    }

    void setNestingAndScope(Reference &ref, const ast::ConstantLit &cnstRef) {
        // if it's a constant we can resolve from the root...
        if (isCBaseConstant(cnstRef)) {
            // then its scope is easy
            auto &entry = nestingStack.front();
            if (!entry.nestingEntry.has_value()) {
                vector<DefinitionRef> refs;
                auto nestingId = nestings.size();
                nestings.emplace_back(move(refs));
                entry.nestingEntry.emplace(nestingId);
            }
            ref.nestingId = *entry.nestingEntry;
            ref.scope = entry.ref;
        } else {
            // otherwise we need to figure out how it's nested in the current scope and mark that
            auto &entry = nestingStack.back();

            if (!entry.nestingEntry.has_value()) {
                vector<DefinitionRef> refs;
                refs.reserve(nestingStack.size());
                // This is effectively trying to do:
                //
                // transform(nestingStack.begin(), nestingStack.end() ...);
                // reverse(refs.begin(), refs.end());
                // refs.pop_back();
                //
                // in a single call.
                transform(nestingStack.rbegin(), nestingStack.rend() - 1, back_inserter(refs),
                          [](auto &entry) { return entry.ref; });
                auto nestingId = nestings.size();
                nestings.emplace_back(move(refs));
                entry.nestingEntry.emplace(nestingId);
            }
            ref.nestingId = *entry.nestingEntry;
            ref.scope = entry.ref;
        }
    }

    void postTransformConstantLit(core::Context ctx, const ast::ConstantLit &original) {
        if (original.original() == nullptr) {
            return;
        }
        if (original.symbol().name(ctx) == core::Names::Constants::AttachedClass()) {
            // This is a reference to a constant like <AttachedClass> that came from the `has_attached_class!` DSL
            // These are not real constant references.
            return;
        }

        auto entry = make_pair(original.loc(), original.symbol());
        auto existing = refsByLoc.find(entry);
        if (existing != refsByLoc.end()) {
            refMap[&original] = existing->second;
            return;
        }

        // Create a new `Reference`
        auto &ref = refs.emplace_back();
        ref.id = refs.size() - 1;
        setNestingAndScope(ref, original);
        ref.loc = original.loc();

        // the reference location is the location of constant, but this might get updated if the reference corresponds
        // to the definition of the constant, because in that case we'll later on extend the location to cover the whole
        // class or assignment
        ref.definitionLoc = original.loc();
        ref.name = QualifiedName::fromFullName(constantName(ctx, original));
        auto sym = original.symbol();
        ref.sym = sym;
        if (!sym.isClassOrModule() || sym != core::Symbols::StubModule()) {
            ref.resolved = QualifiedName::fromFullName(symbolName(ctx, sym));
        }
        ref.is_defining_ref = false;
        // now, add it to the refmap
        refMap[&original] = ref.id;
        refsByLoc.emplace(move(entry), ref.id);
    }

    void postTransformAssign(core::Context ctx, const ast::Assign &original) {
        // autogen only cares about constant assignments/definitions, so bail otherwise
        auto lhs = ast::cast_tree<ast::ConstantLit>(original.lhs);
        if (lhs == nullptr || lhs->original() == nullptr) {
            return;
        }

        if (lhs->symbol().name(ctx) == core::Names::Constants::AttachedClass()) {
            // has_attached_class! create constant assignments that look like `<AttachedClass> = type_member`
            // which do not actually exist at runtime.
            return;
        }

        if (ctx.file.data(ctx).isRBI()) {
            // We are only concerned with references in RBI files so that dependencies can be accurately tracked.
            // Definitions of casgns are not needed.
            return;
        }

        // Create the Definition for it
        auto &def = defs.emplace_back();
        def.id = defs.size() - 1;

        // if the RHS is _also_ a constant, then this is an alias
        auto rhs = ast::cast_tree<ast::ConstantLit>(original.rhs);
        if (rhs && rhs->symbol().exists() && !rhs->symbol().isTypeAlias(ctx)) {
            def.type = Definition::Type::Alias;
            // since this is a `post`- method, then we've already created a `Reference` for the constant on the
            // RHS. Mark this `Definition` as an alias for it.
            ENFORCE(!refMap.empty());
            def.aliased_ref = refMap[rhs];
        } else if (lhs->symbol().exists() && lhs->symbol().isTypeAlias(ctx)) {
            // if the LHS has already been annotated as a type alias by the namer, the definition is (by definition,
            // hah) a type alias.
            def.type = Definition::Type::TypeAlias;
        } else {
            // if the RHS _isn't_ just a constant literal, then this is a constant definition.
            def.type = Definition::Type::Casgn;
        }

        // We also should already have a `Reference` for the name of this constant (because this is running after the
        // pre-traversal of the constant) so find that
        ENFORCE(!refMap.empty());
        auto &ref = refs[refMap[lhs].id()];
        // ...and mark that this is the defining ref for that one
        def.defining_ref = ref.id;
        // ...we also store the new symbol reference
        def.sym = ref.sym;
        ref.is_defining_ref = true;
        ref.definitionLoc = original.loc;

        // Constant definitions always count as non-empty behavior-defining definitions
        //
        // TODO(jez) Namer doesn't agree. Under autogen, the rewriters that turn something like
        // `Foo = Struct.new(...) do ... end` into a class are off, so autogen sees a constant
        // assignment here, which defines behavior. Without autogen, namer sees the `ClassDef` that the
        // rewriter builds, and rewriter-built definitions never define behavior. So reopening `Foo`
        // with behavior in another file is an error for pay-server's autoloader, but not for
        // `--uniquely-defined-behavior`. Namer should match autogen here; see the TODO on
        // `hasResolvedAncestor`.
        def.defines_behavior = true;
        def.is_empty = false;
    }

    void preTransformSend(core::Context ctx, const ast::Send &original) {
        // This means it's a `require`; mark it as such
        if (original.flags.isPrivateOk && original.fun == core::Names::require() && original.numPosArgs() == 1) {
            auto lit = ast::cast_tree<ast::Literal>(original.getPosArg(0));
            if (lit && lit->isString()) {
                requireStatements.emplace_back(lit->asString());
            }
        }
    }

    ParsedFile parsedFile() {
        ParsedFile out;
        out.nestings = move(nestings);
        out.refs = move(refs);
        out.defs = move(defs);
        out.requireStatements = move(requireStatements);
        return out;
    }
};

// Convert a Sorbet `ParsedFile` into an Autogen `ParsedFile` by walking it as above and also recording the checksum of
// the current file
ParsedFile Autogen::generate(core::Context ctx, ast::ParsedFile tree, const CRCBuilder &crcBuilder, bool leakTrees) {
    AutogenWalk walk;
    ast::ConstTreeWalk::apply(ctx, walk, tree.tree);

    if (leakTrees) {
        // Leak the tree, as we only run autogen in batch mode
        intentionallyLeakMemory(tree.tree.release());
    }

    auto pf = walk.parsedFile();
    pf.path = string(tree.file.data(ctx).path());
    auto src = tree.file.data(ctx).source();
    pf.cksum = crcBuilder.crc32(src);
    pf.file = tree.file;
    return pf;
}

} // namespace sorbet::autogen
