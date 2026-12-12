#include "core/errors/resolver.h"
#include "absl/strings/escaping.h"
#include "absl/strings/strip.h"
#include "ast/Helpers.h"
#include "ast/Trees.h"
#include "ast/ast.h"
#include "ast/treemap/treemap.h"
#include "common/FileOps.h"
#include "common/sort/sort.h"
#include "core/Error.h"
#include "core/Names.h"
#include "core/StrictLevel.h"
#include "core/core.h"
#include "core/errors/internal.h"
#include "core/errors/packager.h"
#include "core/lsp/TypecheckEpochManager.h"
#include "resolver/CorrectTypeAlias.h"
#include "resolver/resolver.h"
#include "resolver/type_syntax/type_syntax.h"

#include "absl/algorithm/container.h"
#include "absl/strings/str_split.h"
#include "common/concurrency/ConcurrentQueue.h"
#include "common/timers/Timer.h"
#include "core/Symbols.h"
#include <utility>
#include <vector>

using namespace std;

namespace sorbet::resolver {
namespace {

/*
 * Note: There are multiple separate tree walks defined in this file, the main
 * ones being:
 *
 * - ResolveConstantsWalk
 * - ResolveSignaturesWalk
 *
 * There are also other important parts of resolver found elsewhere in the
 * resolver/ package (GlobalPass, type_syntax). Below we describe
 * ResolveConstantsWalk, which is particularly sophisticated.
 *
 *                                - - - - -
 *
 * Ruby supports resolving constants via ancestors--superclasses and mixins.
 * Since superclass and mixins are themselves constant references, we thus may
 * not be able to resolve certain constants until after we've resolved others.
 *
 * To solve this, we collect any failed resolutions in a number of TODO lists,
 * and iterate over them to a fixed point (namely, either all constants
 * resolve, or no new constants resolve and we stub out any that remain).
 * In practice this fixed point computation terminates after 3 or fewer passes
 * on most real codebases.
 *
 * The four TODO lists that this loop maintains are:
 *
 *  - constants to be resolved
 *  - ancestors to be filled that require constants to be resolved
 *  - class aliases (class aliases know the symbol they alias to)
 *  - type aliases (type aliases know the fully parsed type of their RHS, and
 *    thus require their RHS to be resolved)
 *
 * Successful resolutions are removed from the lists, and then we loop again.
 * We track all these lists separately for the dual reasons that
 *
 * 1. Upon successful resolution, we need to do additional work (mutating the
 *    symbol table to reflect the new ancestors) and
 * 2. Resolving those constants potentially renders additional constants
 *    resolvable, and so if any resolution succeeds, we need to keep looping in
 *    the outer loop.
 *
 * We also track failure in the item, in order to distinguish a thing left in the
 * list because we simply haven't succeeded yet and a thing left in the list
 * because we have actively found a failure. For example, we might know that a
 * given constant is unresolvable by Sorbet because it was qualified under
 * not-a-constant: we mark this kind of job `resolution_failed`. The reason for
 * this is unresolved constants are set to noSymbol, and once constant resolution
 * has truly finished, we want to know which remaining failed jobs we need to set
 * to a sensible default value. (Setting a conceptually failed job to untyped()
 * before we've completed this loop can occasionally cause other jobs to
 * non-deterministically half-resolve in the presence of multiple errors---c.f.
 * issue #1126 on Github---so we mark jobs as failed rather than reporting an
 * error and "resolving" them as untyped during the loop.)
 *
 * After the above passes:
 *
 * - ast::UnresolvedConstantLit nodes (constants that have a NameRef) are
 *   replaced with ast::ConstantLit nodes (constants that have a SymbolRef).
 * - Every constant SymbolRef has enough to completely understand it's own
 *   place in the ancestor hierarchy.
 * - Every type alias symbol carries with it the type it should be treated as.
 *
 * The resolveConstants method is the best place to start if you want to browse
 * the fixed point loop at a high level.
 */

bool isT(ast::ExpressionPtr &expr) {
    auto tMod = ast::cast_tree<ast::ConstantLit>(expr);
    return tMod && tMod->symbol() == core::Symbols::T();
}

bool isTClassOf(ast::ExpressionPtr &expr) {
    auto send = ast::cast_tree<ast::Send>(expr);

    if (send == nullptr) {
        return false;
    }

    if (!isT(send->recv)) {
        return false;
    }

    return send->fun == core::Names::classOf();
}

bool isGenericType(ast::ExpressionPtr &expr) {
    auto send = ast::cast_tree<ast::Send>(expr);
    return send && send->fun == core::Names::squareBrackets() && ast::isa_tree<ast::ConstantLit>(send->recv);
}

// Whether some `sealed!` in `a` is in the same file as some `sealed!` in `b`.
bool sealedInSameFile(const core::GlobalState &gs, core::ClassOrModuleRef a, core::ClassOrModuleRef b) {
    if (!a.data(gs)->flags.isSealed || !b.data(gs)->flags.isSealed) {
        return false;
    }
    auto bLocs = b.data(gs)->sealedLocs(gs);
    return absl::c_any_of(a.data(gs)->sealedLocs(gs), [&](auto aLoc) {
        return absl::c_any_of(bLocs, [&](auto bLoc) { return aLoc.file() == bLoc.file(); });
    });
}

const UnorderedMap<core::NameRef, string> COMMON_TYPOS = {
    {core::Names::Constants::Int(), "Integer"s},
    {core::Names::Constants::Timestamp(), "Time"s},
    {core::Names::Constants::Bool(), "T::Boolean"s},
    {core::Names::Constants::Boolean(), "T::Boolean"s},
};

ast::Send *isKernelProcOrLambda(ast::ExpressionPtr &expr) {
    auto send = ast::cast_tree<ast::Send>(expr);
    if (send == nullptr || send->hasNonBlockArgs() ||
        (send->fun != core::Names::lambda() && send->fun != core::Names::proc())) {
        return nullptr;
    }

    auto recv = ast::cast_tree<ast::ConstantLit>(send->recv);
    if (recv == nullptr || recv->symbol() != core::Symbols::Kernel()) {
        return nullptr;
    }

    return send;
}

class ResolveConstantsWalk {
    friend class ResolveSanityCheckWalk;

private:
    struct Nesting {
        const shared_ptr<Nesting> parent;
        const core::SymbolRef scope;

        // Marked `true` if we see a constant lit used under this scope. If it's true, this will trigger validation of
        // the scope as it's being popped in `postTransformClassDef`. Additionally, `postTransformClassDef` will
        // propagate the flag's state to parent scopes, ensuring that all are checked when constant resolution is
        // triggered in a child scope.
        bool runtimeResolutionPresent = false;

        // Marked `true` when we open a scope that is part of a package namespace.
        bool checkPackageRegistry = false;

        Nesting(core::Context ctx, shared_ptr<Nesting> parent, core::SymbolRef scope)
            : parent(std::move(parent)), scope(scope) {
            if (ctx.state.packageDB().enabled()) {
                this->checkPackageRegistry =
                    scope.isClassOrModule() && scope.asClassOrModuleRef().data(ctx)->packageRegistryOwner.exists();
            }
        }
    };
    CheckSize(Nesting, 24, 8);

    shared_ptr<Nesting> nesting_;
    // True while resolving a ClassDef's mixin ancestors (everything other than a class's superclass).
    bool inMixinAncestor_ = false;

    // Map of SymbolRef to first location of a symbol definition in a file. This is used for out-of-order reference
    // checking. When present in this map, the loc stored is different than a symbol's canonical loc. Specifically,
    // in case there are multiple definitions of a symbol in the same file, we store the loc of the *first* one.
    UnorderedMap<core::SymbolRef, core::LocOffsets> firstDefinitionLocs;

    // Increments to track whether we're at a class top level or whether we're inside a block/method body.
    int loadScopeDepth_;

    bool loadTimeScope() {
        return loadScopeDepth_ == 0;
    }

    enum class PackageCursorPosition : uint8_t {
        // This constant path does not correspond to anything in the package registry.
        None,
        // The cursor names a package-registry namespace, but not a package.
        NamespacePrefix,
        // This component of the constant path names a package exactly.
        PackageBoundary,
        // The path has continued beyond a package, while the cursor remains at that package.
        PackageMember,
    };

    struct ConstantResolutionItem {
        shared_ptr<Nesting> scope;
        ast::ConstantLit *out;
        core::ClassOrModuleRef packageRegistryCursor;
        bool resolutionFailed : 1 = false;
        bool isOutermost : 1 = true;
        // Whether this constant is (part of) one of a ClassDef's mixin ancestors. Namer copies the arguments of
        // `include` and `extend` into the ClassDef's ancestors, but leaves the sends in the class body too, so resolver
        // resolves these constants twice. Errors are only reported for the copy in the class body.
        bool isMixinAncestor : 1 = false;
        PackageCursorPosition packageCursorPosition = PackageCursorPosition::None;

        ConstantResolutionItem() = default;
        ConstantResolutionItem(shared_ptr<Nesting> scope, ast::ConstantLit *lit) : scope(move(scope)), out(lit) {}
        ConstantResolutionItem(shared_ptr<Nesting> scope, ast::ConstantLit *lit,
                               core::ClassOrModuleRef packageRegistryCursor, bool isOutermost,
                               PackageCursorPosition packageCursorPosition)
            : scope(move(scope)), out(lit), packageRegistryCursor(packageRegistryCursor), isOutermost(isOutermost),
              packageCursorPosition(packageCursorPosition) {}
        ConstantResolutionItem(ConstantResolutionItem &&rhs) noexcept = default;
        ConstantResolutionItem &operator=(ConstantResolutionItem &&rhs) noexcept = default;

        ConstantResolutionItem(const ConstantResolutionItem &rhs) = delete;
        const ConstantResolutionItem &operator=(const ConstantResolutionItem &rhs) = delete;
    };
    CheckSize(ConstantResolutionItem, 32, 8);

    template <class T> struct ResolveItems {
        core::FileRef file;
        vector<T> items;

        ResolveItems(core::FileRef file, vector<T> &&items) : file(file), items(move(items)) {};
    };

    struct PackageReference {
        core::packages::MangledName mangledName;
        core::packages::PackageReferenceInfo referenceInfo;
    };

    struct AncestorResolutionItem {
        ast::ConstantLit *ancestor;
        core::ClassOrModuleRef klass;

        bool isSuperclass; // true if superclass, false for mixin
        bool isInclude;    // true if include, false if extend
        optional<uint16_t> mixinIndex;
        optional<core::packages::PackageInfo::CanModifyResult> canModify;

        AncestorResolutionItem() = default;
        AncestorResolutionItem(AncestorResolutionItem &&rhs) noexcept = default;
        AncestorResolutionItem &operator=(AncestorResolutionItem &&rhs) noexcept = default;

        AncestorResolutionItem(const AncestorResolutionItem &rhs) = delete;
        const AncestorResolutionItem &operator=(const AncestorResolutionItem &rhs) = delete;
    };

    struct ClassAliasResolutionItem {
        core::SymbolRef lhs;
        ast::ConstantLit *rhs;

        ClassAliasResolutionItem(core::SymbolRef lhs, ast::ConstantLit *rhs) : lhs(lhs), rhs(rhs) {}

        ClassAliasResolutionItem() = default;
        ClassAliasResolutionItem(ClassAliasResolutionItem &&) noexcept = default;
        ClassAliasResolutionItem &operator=(ClassAliasResolutionItem &&rhs) noexcept = default;

        ClassAliasResolutionItem(const ClassAliasResolutionItem &) = delete;
        const ClassAliasResolutionItem &operator=(const ClassAliasResolutionItem &) = delete;
    };

    struct TypeAliasResolutionItem {
        core::SymbolRef lhs;
        core::FileRef file;
        ast::ExpressionPtr *rhs;

        TypeAliasResolutionItem(core::SymbolRef lhs, core::FileRef file, ast::ExpressionPtr *rhs)
            : lhs(lhs), file(file), rhs(rhs) {}

        TypeAliasResolutionItem(TypeAliasResolutionItem &&) noexcept = default;
        TypeAliasResolutionItem &operator=(TypeAliasResolutionItem &&rhs) noexcept = default;

        TypeAliasResolutionItem(const TypeAliasResolutionItem &) = delete;
        const TypeAliasResolutionItem &operator=(const TypeAliasResolutionItem &) = delete;
    };

    struct ClassMethodsResolutionItem {
        core::FileRef file;
        core::SymbolRef owner;
        ast::Send *send;

        ClassMethodsResolutionItem(core::FileRef file, core::SymbolRef owner, ast::Send *send)
            : file(file), owner(owner), send(send) {}

        ClassMethodsResolutionItem(ClassMethodsResolutionItem &&) noexcept = default;
        ClassMethodsResolutionItem &operator=(ClassMethodsResolutionItem &&rhs) noexcept = default;

        ClassMethodsResolutionItem(const ClassMethodsResolutionItem &) = delete;
        const ClassMethodsResolutionItem &operator=(const ClassMethodsResolutionItem &) = delete;
    };

    struct RequireAncestorResolutionItem {
        core::FileRef file;
        core::ClassOrModuleRef owner;
        ast::Send *send;

        RequireAncestorResolutionItem(core::FileRef file, core::ClassOrModuleRef owner, ast::Send *send)
            : file(file), owner(owner), send(send) {}

        RequireAncestorResolutionItem(RequireAncestorResolutionItem &&) noexcept = default;
        RequireAncestorResolutionItem &operator=(RequireAncestorResolutionItem &&rhs) noexcept = default;

        RequireAncestorResolutionItem(const RequireAncestorResolutionItem &) = delete;
        const RequireAncestorResolutionItem &operator=(const RequireAncestorResolutionItem &) = delete;
    };

    vector<ConstantResolutionItem> todo_;
    vector<AncestorResolutionItem> todoAncestors_;
    vector<ClassAliasResolutionItem> todoClassAliases_;
    vector<TypeAliasResolutionItem> todoTypeAliases_;
    vector<ClassMethodsResolutionItem> todoClassMethods_;
    vector<RequireAncestorResolutionItem> todoRequiredAncestors_;
    vector<PackageReference> packageReferences_;

    static bool shadowedByPackage(core::Context ctx, core::ClassOrModuleRef scope, core::NameRef name) {
        auto packageRegistryScope = scope.data(ctx)->packageRegistryOwner;
        if (!packageRegistryScope.exists()) {
            return false;
        }

        // If the symbol exists in the package registry, but not outside of it, that could mean that we're seeing a
        // reference to a package that hasn't been processed yet.
        auto lookup = packageRegistryScope.data(ctx)->findMemberNoDealias(name);
        if (!lookup.exists() || !lookup.isClassOrModule()) {
            return false;
        }

        // If the symbol doesn't correspond directly to a package name, we can't make assumptions about how it's
        // introduced, and must assume that it would be resolvable at runtime.
        if (!cursorIsPackage(ctx, lookup.asClassOrModuleRef())) {
            return true;
        }

        // If we have imported the package that owns this symbol, we can allow symbol resolution to continue, as we know
        // that while the package does own that namespace, it does not define it.
        if (canReferencePackage(ctx, core::packages::MangledName(lookup.asClassOrModuleRef()))) {
            return false;
        }

        // At this point, we know that this refers to a package that wasn't imported, and that hasn't been seen yet, so
        // shadowing is possible.
        return true;
    }

    struct ResolveLhsResult {
        core::SymbolRef symbol;
        // Whether `name` isn't a member of any of the lexical scopes in `nesting`, and was instead found in an
        // ancestor of the innermost one.
        bool foundInAncestor = false;
    };

    static ResolveLhsResult resolveLhs(core::Context ctx, const Nesting *nesting, core::NameRef name) {
        auto *scope = nesting;
        while (scope != nullptr) {
            if (scope->scope.isClassOrModule()) {
                // We don't want to rely on existing information in the symbol table for the
                // fast path in LSP, but we do need to explicitly look through type template
                // static fields to find the field on the singleton class.
                auto lookup = scope->scope.asClassOrModuleRef().data(ctx)->findMemberNoDealias(name);
                if (lookup.isStaticField(ctx)) {
                    if (lookup.asFieldRef().data(ctx)->isClassAlias()) {
                        auto dealiased = lookup.dealias(ctx);
                        if (dealiased.isTypeMember() &&
                            dealiased.asTypeMemberRef().data(ctx)->owner ==
                                lookup.owner(ctx).asClassOrModuleRef().data(ctx)->lookupSingletonClass(ctx)) {
                            // This static field is a shim that exists only so that `MyTypeTemplate` resolves as normal
                            // constant literal by looking for the thing with that name on the singleton class.
                            // Should never be leaked externally, so in this case we forcibly dealias.
                            lookup = dealiased;
                        }
                    }
                }

                if (lookup.exists()) {
                    return {lookup, false};
                }

                if (scope->checkPackageRegistry && shadowedByPackage(ctx, scope->scope.asClassOrModuleRef(), name)) {
                    return {core::SymbolRef(), false};
                }
            }
            scope = scope->parent.get();
        }
        return {nesting->scope.asClassOrModuleRef().data(ctx)->findMemberTransitiveNoDealias(ctx, name), true};
    }

    static bool isAlreadyResolved(core::Context ctx, const ast::ConstantLit &original) {
        auto sym = original.symbol();
        if (!sym.exists()) {
            return false;
        }
        if (sym.isTypeAlias(ctx)) {
            return sym.asFieldRef().data(ctx)->resultType != nullptr;
        }
        return true;
    }

    class ResolutionChecker {
    public:
        bool seenUnresolved = false;

        void postTransformConstantLit(core::Context ctx, const ast::ConstantLit &original) {
            seenUnresolved |= !isAlreadyResolved(ctx, original);
        };
    };

    static bool isFullyResolved(core::Context ctx, const ast::ExpressionPtr &expression) {
        ResolutionChecker checker;
        ast::ConstTreeWalk::apply(ctx, checker, expression);
        return !checker.seenUnresolved;
    }

    static bool shouldCheckPackage(core::Context ctx) {
        return ctx.state.packageDB().enabled() && !ctx.file.data(ctx).isPackage(ctx) &&
               ctx.state.packageDB().getPackageNameForFile(ctx.file).exists();
    }

    static bool canReferencePackage(core::Context ctx, core::packages::MangledName otherPackage) {
        if (!otherPackage.exists()) {
            return true;
        }

        auto &packageDB = ctx.state.packageDB();
        auto currentPackage = packageDB.getPackageNameForFile(ctx.file);
        if (!currentPackage.exists() || currentPackage == otherPackage) {
            return true;
        }

        auto &currentPackageInfo = packageDB.getPackageInfo(currentPackage);
        ENFORCE(currentPackageInfo.exists());
        auto *import = currentPackageInfo.importsPackage(otherPackage);
        return import != nullptr;
    }

    static bool isStrictPackagePrefix(core::Context ctx, core::packages::MangledName prefix,
                                      core::packages::MangledName package) {
        auto cur = package.owner;
        while (cur.exists() && cur != core::Symbols::root()) {
            cur = cur.data(ctx)->owner;
            if (cur == prefix.owner) {
                return true;
            }
        }
        return false;
    }

    static bool isStrictPrefixOfAvailablePackage(core::Context ctx, core::packages::MangledName otherPackage) {
        if (!otherPackage.exists()) {
            return false;
        }

        auto &packageDB = ctx.state.packageDB();
        auto currentPackage = packageDB.getPackageNameForFile(ctx.file);
        if (!currentPackage.exists()) {
            return false;
        }
        auto &currentPackageInfo = packageDB.getPackageInfo(currentPackage);

        // TODO(jez) This could be more efficient if we had something like a trie of imported package names,
        // but for the time being this at least works.
        if (isStrictPackagePrefix(ctx, otherPackage, currentPackage)) {
            return true;
        }
        for (const auto &import : currentPackageInfo.importedPackageNames) {
            if (isStrictPackagePrefix(ctx, otherPackage, import.mangledName)) {
                return true;
            }
        }
        return false;
    }

    static bool cursorIsPackage(core::Context ctx, core::ClassOrModuleRef cursor) {
        ENFORCE(cursor.exists());
        return ctx.state.packageDB().getPackageInfo(core::packages::MangledName(cursor)).exists();
    }

    // Find load-time out-of-order references.
    // Algorithm:
    // if resolved symbol is only defined in the current file, and
    //    the definition is after the reference loc,
    // then, report an error.
    static void checkReferenceOrder(core::Context ctx, core::SymbolRef resolutionResult,
                                    const ast::UnresolvedConstantLit &c,
                                    const UnorderedMap<core::SymbolRef, core::LocOffsets> &firstDefinitionLocs) {
        if (!ctx.file.data(ctx).isRBI() && resolutionResult.exists() &&
            resolutionResult.isOnlyDefinedInFile(ctx.state, ctx.file)) {
            core::LocOffsets defLoc;
            const auto it = firstDefinitionLocs.find(resolutionResult);

            if (it != firstDefinitionLocs.end()) {
                // Use the loc from the local first defs table, if it exists.
                // When the symbol is declared multiple times in the same file, we want to ensure that
                // we compare against the *first* definition.
                defLoc = it->second;
            } else {
                // If the symbol isn't in the local first defs table, that means its loc
                // in the symbol table is the same as its first definition in this file.
                // (We skip storing redundant information in firstDefinitionLocs to save memory)
                defLoc = resolutionResult.loc(ctx).offsets();
            }

            // Check for ordering between reference loc and definition loc.
            const auto &refLoc = c.loc;
            if (defLoc.beginPos() > refLoc.endPos()) {
                if (auto e = ctx.beginError(c.loc, core::errors::Resolver::OutOfOrderConstantAccess)) {
                    e.setHeader("`{}` referenced before it is defined", resolutionResult.show(ctx));
                    e.addErrorLine(ctx.locAt(defLoc), "Defined here");
                }
            }
        }
    }

    static bool isMarkedPackagePrivate(core::Context ctx, core::SymbolRef sym) {
        if (sym.isClassOrModule()) {
            return sym.asClassOrModuleRef().data(ctx)->flags.isPackagePrivate;
        }
        return sym.isStaticField(ctx) && sym.asFieldRef().data(ctx)->flags.isPackagePrivate;
    }

    // Returns the constant marked `package_private!` that covers `sym` (`sym` itself, or its nearest enclosing
    // namespace in `package` that's marked), or `noSymbol` if nothing covers it.
    //
    // Namer only flags the marked symbol itself, so this has to walk the owner chain. Most callers don't need it: see
    // `canReferencePackagePrivate`.
    static core::SymbolRef packagePrivateMarker(core::Context ctx, core::SymbolRef sym,
                                                core::packages::MangledName package) {
        while (sym.exists() && sym != core::Symbols::root()) {
            if (sym.isClassOrModule() && sym.asClassOrModuleRef().data(ctx)->package != package) {
                break;
            }
            if (isMarkedPackagePrivate(ctx, sym)) {
                return sym;
            }
            sym = sym.owner(ctx);
        }
        return core::Symbols::noSymbol();
    }

    // Whether the current file may reference `result`, which belongs to `otherPackage`, if `result` is covered by a
    // `package_private!` marker. Reports an error the first time it says no.
    static bool canReferencePackagePrivate(core::Context ctx, ConstantResolutionItem &job, core::SymbolRef result,
                                           bool foundInAncestor, core::packages::MangledName otherPackage,
                                           vector<PackageReference> &packageReferences) {
        auto &packageDB = ctx.state.packageDB();
        if (!otherPackage.exists()) {
            return true;
        }
        auto currentPackage = packageDB.getPackageNameForFile(ctx.file);
        if (!currentPackage.exists() || packageDB.getPackageInfo(currentPackage).canAccessInternalsOf(otherPackage) ||
            packageDB.allowRelaxedPackagerChecksFor(currentPackage)) {
            return true;
        }

        // Checking `result`'s own marker is almost always enough:
        //
        // - A constant literal with a scope resolves each component of the scope first, so if `Outer` is marked,
        //   `Outer::Inner` is refused at `Outer`, and never gets as far as `Inner`. (A class alias of `Outer` could
        //   skip over it, but defining a public class alias of a package-private constant is an error.)
        // - An unscoped constant literal found in one of its lexical scopes is a member of a namespace enclosing the
        //   current file, which can only be marked if it's in the current package.
        //
        // That leaves an unscoped constant literal found in an ancestor. The marker that covers it can be anywhere in
        // the ancestor's owner chain, since the ancestor was never named.
        core::SymbolRef marker;
        if (foundInAncestor) {
            marker = packagePrivateMarker(ctx, result, otherPackage);
        } else if (isMarkedPackagePrivate(ctx, result)) {
            marker = result;
        }
        if (!marker.exists()) {
            return true;
        }

        // Like for any other constant that resolves but can't be referenced, refuse to resolve it. Unlike for an
        // import error, nothing about the current file could change that, so report the error now, and use
        // `resolutionFailed` to avoid reporting it again (or reporting the constant as unresolved, or reporting
        // later components of the constant literal).
        if (!job.resolutionFailed && !job.isMixinAncestor) {
            auto &pkg = packageDB.getPackageInfo(otherPackage);
            if (auto e = ctx.beginError(job.out->original()->loc, core::errors::Packager::PackagePrivateConstant)) {
                if (marker == result) {
                    e.setHeader("`{}` is `{}` in package `{}`", result.show(ctx), "package_private!", pkg.show(ctx));
                } else {
                    e.setHeader("`{}` is package-private, because `{}` is `{}` in package `{}`", result.show(ctx),
                                marker.show(ctx), "package_private!", pkg.show(ctx));
                }
                e.addErrorLine(marker.loc(ctx), "`{}` defined here", marker.show(ctx));
                e.addErrorNote("Only `{}` and packages that import it with `{}` may reference it", pkg.show(ctx),
                               "uses_internals: true");
            }
            // The reference still depends on `otherPackage`. Without recording it, `--gen-packages` would remove the
            // import that this reference needs, then add it back on the next run.
            addPackageReference(
                packageReferences,
                PackageReference{otherPackage, {.importNeeded = false, .causesModularityError = false}});
        }
        job.resolutionFailed = true;
        return false;
    }

    // Ensures that we only allow resolving `job` to `result` if the package imports allow it
    static core::SymbolRef enforcePackageBoundary(core::Context ctx, ConstantResolutionItem &job,
                                                  core::SymbolRef result, bool foundInAncestor,
                                                  vector<PackageReference> &packageReferences) {
        if (!shouldCheckPackage(ctx) || !result.exists()) {
            return result;
        }
        auto enclosing = result.enclosingClass(ctx);
        core::packages::MangledName otherPackage;
        if (enclosing.isPackageSpecSymbol(ctx)) {
            if (!cursorIsPackage(ctx, enclosing)) {
                // This is an intermediate package-registry namespace. Preserve it so resolution can continue
                // looking for a package nested beneath it.
                return result;
            }
            otherPackage = core::packages::MangledName(enclosing);
        } else {
            otherPackage = enclosing.data(ctx)->package;
        }
        if (canReferencePackage(ctx, otherPackage)) {
            if (!canReferencePackagePrivate(ctx, job, result, foundInAncestor, otherPackage, packageReferences)) {
                return core::Symbols::noSymbol();
            }
            return result;
        }
        if (!job.isOutermost && isStrictPrefixOfAvailablePackage(ctx, otherPackage)) {
            return result;
        }

        // Prevent the constant from resolving (even though it resolved) because it's not imported
        job.packageRegistryCursor = otherPackage.owner;
        job.packageCursorPosition = PackageCursorPosition::PackageBoundary;
        return core::Symbols::noSymbol();
    }

    // The package that `job` depends on, now that it has resolved to `symbol`, if that's another package.
    //
    // Each component of a constant literal can depend on a different package. For `A::Alias::Thing`, where
    // `A::Alias` is a class alias for a constant in another package, `Alias` depends on `A`, and `Thing` on the other
    // package.
    static optional<PackageReference> packageReference(core::Context ctx, const ConstantResolutionItem &job,
                                                       core::SymbolRef symbol) {
        // The copy of a mixin ancestor in the class body records the reference.
        if (!shouldCheckPackage(ctx) || job.isMixinAncestor) {
            return nullopt;
        }
        if (!symbol.isClassOrModule() && !symbol.isFieldOrStaticField()) {
            return nullopt;
        }
        if (!job.isOutermost && symbol.isClassOrModule() &&
            symbol.asClassOrModuleRef().data(ctx)->packageRegistryOwner.exists()) {
            // We're still on the `packageRegistryOwner` path to a constant. Defer until we're off that path, or reach
            // the outermost component.
            return nullopt;
        }
        auto enclosing = symbol.enclosingClass(ctx);
        if (enclosing.isPackageSpecSymbol(ctx)) {
            // This is a placeholder symbol that we've resolved a missing constant to (for the purpose of reporting
            // the outermost missing constant as the one to import). `constantResolutionFailed` will handle tracking
            // the final missing package. (These symbols are only real constants in `__package.rb` files, which
            // returned above.)
            return nullopt;
        }
        auto otherPackage = enclosing.data(ctx)->package;
        auto &packageDB = ctx.state.packageDB();
        auto currentPackage = packageDB.getPackageNameForFile(ctx.file);
        if (!otherPackage.exists() || otherPackage == currentPackage) {
            return nullopt;
        }

        auto &currentPackageInfo = packageDB.getPackageInfo(currentPackage);
        if (currentPackageInfo.importsPackage(otherPackage) != nullptr) {
            // The constant resolved, and constant resolution is import-aware, so no import is needed.
            return PackageReference{otherPackage, {.importNeeded = false, .causesModularityError = false}};
        }
        // This can only be a namespace prefix of an imported package, which `enforcePackageBoundary` allows.
        return nullopt;
    }

    static void addPackageReference(vector<PackageReference> &references, PackageReference reference) {
        // A file references few distinct packages, so a linear search is cheaper than a map. Merging here keeps
        // each file's list to one entry per package, however many constant literals reference it.
        auto existing =
            absl::c_find_if(references, [=](const auto &entry) { return entry.mangledName == reference.mangledName; });
        if (existing == references.end()) {
            references.emplace_back(reference);
        } else {
            existing->referenceInfo.importNeeded |= reference.referenceInfo.importNeeded;
            existing->referenceInfo.causesModularityError |= reference.referenceInfo.causesModularityError;
        }
    }

    // Package references are collected on worker threads, and recorded in the package DB on the main thread.
    static void trackPackageReferences(core::GlobalState &gs, vector<ResolveItems<PackageReference>> &references) {
        for (auto &fileReferences : references) {
            auto package = gs.packageDB().getPackageNameForFile(fileReferences.file);
            ENFORCE(package.exists());
            auto packageInfo = gs.packageDB().getPackageInfoNonConst(package);
            for (auto &[otherPackage, referenceInfo] : fileReferences.items) {
                packageInfo->trackPackageReference(fileReferences.file, otherPackage, referenceInfo);
            }
        }
        references.clear();
    }

    static core::SymbolRef resolveConstant(core::Context ctx, ConstantResolutionItem &job,
                                           vector<PackageReference> &packageReferences) {
        auto &c = *job.out->original();
        if (ast::isa_tree<ast::EmptyTree>(c.scope)) {
            auto [result, foundInAncestor] = resolveLhs(ctx, job.scope.get(), c.cnst);
            if (!result.exists()) {
                return result;
            }

            return enforcePackageBoundary(ctx, job, result, foundInAncestor, packageReferences);
        }
        if (auto id = ast::cast_tree<ast::ConstantLit>(c.scope)) {
            auto sym = id->symbol();
            if (!sym.exists()) {
                // Still waiting for scope to be resolved. Don't mark resolutionFailed yet, just
                // return noSymbol so that this job is picked up on the next time through the loop.
                return core::Symbols::noSymbol();
            }

            if (sym.isTypeAlias(ctx) && !job.resolutionFailed) {
                if (!job.isMixinAncestor) {
                    if (auto e = ctx.beginError(c.loc, core::errors::Resolver::ConstantInTypeAlias)) {
                        e.setHeader("Resolving constants through type aliases is not supported");
                    }
                }
                job.resolutionFailed = true;
                return core::Symbols::noSymbol();
            }

            auto resolved = sym.dealias(ctx);
            core::SymbolRef result;
            if (resolved.isClassOrModule()) {
                result = resolved.asClassOrModuleRef().data(ctx)->findMemberNoDealias(c.cnst);
            }

            // Private constants are allowed to be resolved, when there is no scope set (the scope is checked above),
            // otherwise we should error out. Private constant references _are not_ enforced inside RBI files.
            if (result.exists() &&
                ((result.isClassOrModule() && result.asClassOrModuleRef().data(ctx)->flags.isPrivate) ||
                 (result.isStaticField(ctx) && result.asFieldRef().data(ctx)->flags.isStaticFieldPrivate)) &&
                !ctx.file.data(ctx).isRBI() && !job.isMixinAncestor) {
                if (auto e = ctx.beginError(c.loc, core::errors::Resolver::PrivateConstantReferenced)) {
                    e.setHeader("Non-private reference to private constant `{}` referenced", result.show(ctx));
                }
            }

            return enforcePackageBoundary(ctx, job, result, /* foundInAncestor */ false, packageReferences);
        }

        if (!job.resolutionFailed && !job.isMixinAncestor) {
            if (auto e = ctx.beginError(c.loc, core::errors::Resolver::DynamicConstant)) {
                e.setHeader("Dynamic constant references are unsupported");
            }
        }
        job.resolutionFailed = true;
        return core::Symbols::noSymbol();
    }

    enum class PackageResolutionAction : uint8_t {
        None,
        DeferToOutermost,
        ReportPackageError,
    };

    // There was an error, but we want to figure out whether to report it...
    // - as a package error now,
    // - as package error in the future (after processing the outermost symbol), or
    // - as a normal "Unable to resolve constant" error
    static PackageResolutionAction packageResolutionAction(core::Context ctx, const ConstantResolutionItem &job,
                                                           bool alreadyReported) {
        if (!shouldCheckPackage(ctx)) {
            return PackageResolutionAction::None;
        }

        auto cursorIdentifiesPackage =
            job.packageRegistryCursor.exists() && cursorIsPackage(ctx, job.packageRegistryCursor);
        auto cursorPackage = core::packages::MangledName(job.packageRegistryCursor);
        auto inaccessibleCursorPackage = cursorIdentifiesPackage && !canReferencePackage(ctx, cursorPackage);

        if (!job.isOutermost && job.packageRegistryCursor.exists() &&
            (!cursorIdentifiesPackage || inaccessibleCursorPackage)) {
            return PackageResolutionAction::DeferToOutermost;
        }

        if (job.isOutermost && !alreadyReported && inaccessibleCursorPackage) {
            bool shouldReport;
            switch (job.packageCursorPosition) {
                case PackageCursorPosition::PackageBoundary:
                    shouldReport = true;
                    break;
                case PackageCursorPosition::PackageMember:
                    shouldReport = !isStrictPrefixOfAvailablePackage(ctx, cursorPackage);
                    break;
                case PackageCursorPosition::None:
                case PackageCursorPosition::NamespacePrefix:
                    shouldReport = false;
                    break;
            }
            if (shouldReport) {
                return PackageResolutionAction::ReportPackageError;
            }
        }

        return PackageResolutionAction::None;
    }

    static bool shouldContinueWithPackageRegistryCursor(core::Context ctx, const ConstantResolutionItem &job) {
        auto cursorIdentifiesPackage =
            job.packageRegistryCursor.exists() && cursorIsPackage(ctx, job.packageRegistryCursor);
        auto cursorIdentifiesAccessiblePackage =
            cursorIdentifiesPackage && canReferencePackage(ctx, core::packages::MangledName(job.packageRegistryCursor));
        // Cross package boundaries to find nested packages, but preserve unresolved accessible package members.
        return !cursorIdentifiesAccessiblePackage ||
               job.packageCursorPosition == PackageCursorPosition::PackageBoundary;
    }

    // Walks the tree back up the scope, but ONLY during error reporting
    //
    // In general, we're trying to avoid having to walk back up the scope for package-related errors,
    // so that processing a constant lit is "final" in some sense.
    //
    // However, if we `DeferToOutermost` for the error, that would report the error loc on the full
    // loc of the outermost literal. I think the errors look better if we can find the actual bad
    // constant, which requires looking back through the scope or storing more state in the job.
    //
    // Walking back seems best, but a second best would be deciding that the juice isn't worth the
    // squeeze, and reporting the errors on the outermost constant's full loc.
    static core::LocOffsets packageBoundaryLoc(core::Context ctx, const ast::UnresolvedConstantLit &original,
                                               core::packages::MangledName package) {
        auto scope = ast::cast_tree<ast::ConstantLit>(original.scope);
        if (scope == nullptr) {
            return original.loc;
        }

        struct Walker {
            core::Context ctx;
            core::packages::MangledName package;
            core::LocOffsets result;

            bool referencesPackage(core::SymbolRef symbol) {
                if (!symbol.exists() || symbol == core::Symbols::todo()) {
                    return false;
                }
                auto enclosing = symbol.enclosingClass(ctx);
                return enclosing.isPackageSpecSymbol(ctx) ? core::packages::MangledName(enclosing) == package
                                                          : enclosing.data(ctx)->package == package;
            }

            bool onRoot(core::LocOffsets loc, core::SymbolRef symbol, bool isConstant) {
                if (isConstant && referencesPackage(symbol)) {
                    result = loc;
                }
                return true;
            }

            bool onPart(core::LocOffsets loc, core::SymbolRef symbol, core::NameRef, bool) {
                if (referencesPackage(symbol)) {
                    // Keep walking toward the root to find the first component that crosses this package boundary.
                    result = loc;
                }
                return true;
            }
        } walker{ctx, package, original.loc};
        scope->walkOriginalPath(walker);
        return walker.result;
    }

    static const int MAX_SUGGESTION_COUNT = 10;

    // We have failed to resolve the constant. We'll need to report the error and stub it so that we can proceed
    static void constantResolutionFailed(core::GlobalState &gs, core::FileRef file, ConstantResolutionItem &job,
                                         int &suggestionCount) {
        core::Context ctx(gs, core::Symbols::root(), file);

        vector<PackageReference> packageReferences;
        auto resolved = resolveConstant(ctx, job, packageReferences);
        for (auto &[otherPackage, referenceInfo] : packageReferences) {
            auto currentPackage = gs.packageDB().getPackageNameForFile(file);
            gs.packageDB()
                .getPackageInfoNonConst(currentPackage)
                ->trackPackageReference(file, otherPackage, referenceInfo);
        }
        if (resolved.exists() && resolved.isTypeAlias(ctx)) {
            auto resolvedField = resolved.asFieldRef();
            if (resolvedField.data(ctx)->resultType == nullptr) {
                // This is actually a use-site error, but we limit ourselves to emitting it once by checking
                // resultType
                auto loc = resolvedField.data(ctx)->loc();
                if (auto e = ctx.state.beginError(loc, core::errors::Resolver::RecursiveTypeAlias)) {
                    e.setHeader("Unable to resolve right hand side of type alias `{}`", resolved.show(ctx));
                    e.addErrorLine(ctx.locAt(job.out->original()->loc), "Type alias used here");
                }

                resolvedField.data(gs)->resultType = core::Types::untyped(resolved);
            }
            job.out->setSymbol(resolved);
            if (auto reference = packageReference(ctx, job, resolved)) {
                auto currentPackage = gs.packageDB().getPackageNameForFile(file);
                gs.packageDB()
                    .getPackageInfoNonConst(currentPackage)
                    ->trackPackageReference(file, reference->mangledName, reference->referenceInfo);
            }
            return;
        }
        if (resolved.exists()) {
            // An inner component may have been resolved to its package-registry cursor earlier in this final pass,
            // allowing this component to resolve now even though the fixed point had previously exhausted itself.
            ENFORCE(resolved.isClassOrModule() && resolved.asClassOrModuleRef().isPackageSpecSymbol(ctx.state));

            if (!job.isOutermost) {
                job.out->setSymbol(resolved);
                return;
            }

            // A package-registry cursor can help resolve later components, but it does not define the runtime constant
            // named by an outermost reference.
            resolved = core::Symbols::noSymbol();
        }
        if (job.resolutionFailed) {
            // we only set this when a job has failed for other reasons and we've already reported an error, and
            // continuing on will only redundantly report that we can't resolve the constant, so bail early here
            job.out->markUnresolved();
            if (auto scope = ast::cast_tree<ast::ConstantLit>(job.out->original()->scope)) {
                // The scope resolved, but we refused to look up a constant through it (e.g., `A::B`
                // where `A` is a type alias). Record the scope like any other explicit scope.
                //
                // Recording `noSymbol` here would instead mean "the scope was stubbed," which tells
                // `fullUnresolvedPath` to keep walking outward into `A`. That's only valid when `A` is
                // itself unresolved and has resolutionScopes.
                ENFORCE(scope->symbol().exists() && scope->symbol() != core::Symbols::StubModule());
                job.out->resolutionScopes()->emplace_back(scope->symbol());
            } else {
                // Dynamic constant reference (e.g., `foo::B`). There is no constant scope to report.
                job.out->resolutionScopes()->emplace_back(core::Symbols::noSymbol());
            }
            return;
        }

        ENFORCE(!resolved.exists());
        ENFORCE(!job.out->symbol().exists());

        auto &original = *job.out->original();
        auto scope = ast::cast_tree<ast::ConstantLit>(original.scope);
        auto scopeWasStubbed = scope != nullptr && scope->symbol() == core::Symbols::StubModule();
        if (shouldCheckPackage(ctx) && !job.isOutermost && job.packageRegistryCursor.exists() && !scopeWasStubbed &&
            shouldContinueWithPackageRegistryCursor(ctx, job)) {
            // Lie, and say that this constant resolves to a `<PackageSpecRegistry>`-scoped symbol.
            //
            // We want to report the import that would make the outermost constant resolve, which
            // requires finding the narrowest package which might own that constant. We can hijack
            // resolution to help us find this by continuing the resolution search on the package
            // spec symbol. Once a future job can't find the symbol, even on the package spec
            // cursor, that's the package we need to import.
            job.out->setSymbol(job.packageRegistryCursor);
            return;
        }

        bool alreadyReported = false;
        job.out->markUnresolved();
        if (auto id = ast::cast_tree<ast::ConstantLit>(original.scope)) {
            auto originalScope = id->symbol();
            if (originalScope == core::Symbols::StubModule()) {
                // If we were trying to resolve some literal like C::D but `C` itself was already stubbed,
                // no need to also report that `D` is missing.
                alreadyReported = true;
                job.out->resolutionScopes()->emplace_back(core::Symbols::noSymbol());
            } else {
                // We were trying to resolve a constant literal that had an explicit scope.
                // Since Sorbet doesn't combine ancestor resolution and explicit scope resolution,
                // we just put a single entry in the resolutionScopes list.
                job.out->resolutionScopes()->emplace_back(originalScope);
            }
        } else {
            auto nesting = job.scope;
            while (true) {
                job.out->resolutionScopes()->emplace_back(nesting->scope);
                if (nesting->parent == nullptr) {
                    break;
                }

                nesting = nesting->parent;
            }
        }

        ENFORCE(!job.out->resolutionScopes()->empty());
        ENFORCE(job.scope->scope != core::Symbols::StubModule());

        // This name is an artifact of parser recovery--no need to leak the parser implementation to the user,
        // because an error will have already been reported.
        auto constantNameMissing = original.cnst == core::Names::Constants::ConstantNameMissing();
        auto suggestScope = job.out->resolutionScopes()->front();
        auto isPackage = ctx.file.data(ctx).isPackage(gs);
        auto isImport = false;
        if (isPackage) {
            // In the case the file is a __package.rb file, and the scope is a PackageSpec-scoped symbol,
            // the resolution error must be in an import statement.
            isImport = suggestScope.asClassOrModuleRef().isPackageSpecSymbol(ctx.state);
        }

        auto packageAction = packageResolutionAction(ctx, job, alreadyReported);
        switch (packageAction) {
            case PackageResolutionAction::ReportPackageError: {
                if (job.isMixinAncestor) {
                    // The copy of this constant in the class body reports the error, and tracks the reference.
                    return;
                }
                auto cursorPackage = core::packages::MangledName(job.packageRegistryCursor);
                auto currentPackage = gs.packageDB().getPackageNameForFile(file);
                auto currentPackageInfo = gs.packageDB().getPackageInfoNonConst(currentPackage);
                auto errorLoc = packageBoundaryLoc(ctx, original, cursorPackage);
                auto referenceInfo = currentPackageInfo->checkReferenceAgainstImports(ctx, errorLoc, cursorPackage);
                ENFORCE(referenceInfo.has_value());
                currentPackageInfo->trackPackageReference(file, cursorPackage, referenceInfo.value());
                return;
            }
            case PackageResolutionAction::DeferToOutermost:
                return;
            case PackageResolutionAction::None:
                break;
        }

        if (constantNameMissing || alreadyReported || job.isMixinAncestor) {
            return;
        }
        if (isImport && gs.packageDB().genPackagesMode() != core::packages::GenPackagesMode::Disabled) {
            // The user has added an import for a package that does not exist. However, in gen-packages mode, we'll
            // delete this import and add the correct import, so no need to report an error here.
            // TODO(neil): Should we add an autocorrect to delete this import outside of gen-packages mode?
            return;
        }

        if (auto e = ctx.beginError(original.loc, core::errors::Resolver::StubConstant)) {
            e.setHeader("Unable to resolve constant `{}`", original.cnst.show(ctx));
            auto foundCommonTypo = false;
            if (ast::isa_tree<ast::EmptyTree>(original.scope)) {
                for (const auto &[from, to] : COMMON_TYPOS) {
                    if (from == original.cnst) {
                        e.didYouMean(to, ctx.locAt(job.out->loc()));
                        foundCommonTypo = true;
                        break;
                    }
                }
            }

            if (!foundCommonTypo && suggestionCount < MAX_SUGGESTION_COUNT && suggestScope.exists() &&
                suggestScope.isClassOrModule()) {
                suggestionCount++;

                core::packages::MangledName filterToPackage;
                if (!isPackage && gs.packageDB().enabled()) {
                    filterToPackage = gs.packageDB().getPackageNameForFile(file);
                }
                auto suggested = suggestScope.asClassOrModuleRef().data(ctx)->findConstantFuzzyMatch(ctx, original.cnst,
                                                                                                     filterToPackage);

                if (suggested.size() > 3) {
                    suggested.resize(3);
                }
                for (auto suggestion : suggested) {
                    const auto replacement = suggestion.symbol.show(ctx);
                    auto replaceLoc = ctx.locAt(job.out->loc());
                    if (replaceLoc.source(ctx) == replacement) {
                        // The replacement is the same as the original.
                        // This can happen for a number of reasons, usually due to things
                        // where one of the names has an unprintable name from a rewriter.
                        // It's confusing to see those bad did you mean and they don't
                        // provide value.
                        continue;
                    }
                    e.didYouMean(replacement, replaceLoc);
                    e.addErrorLine(suggestion.symbol.loc(ctx), "`{}` defined here", replacement);
                }
            }
        }
    }

    static bool resolveConstantJob(core::Context ctx, ConstantResolutionItem &job,
                                   vector<PackageReference> &packageReferences) {
        if (isAlreadyResolved(ctx, *job.out)) {
            return true;
        }
        auto resolved = resolveConstant(ctx, job, packageReferences);
        if (!resolved.exists()) {
            return false;
        }
        if (resolved.isTypeAlias(ctx) && resolved.asFieldRef().data(ctx)->resultType == nullptr) {
            return false;
        }

        job.out->setSymbol(resolved);
        if (auto reference = packageReference(ctx, job, resolved)) {
            addPackageReference(packageReferences, *reference);
        }
        return true;
    }

    struct ResolveConstantsWorkerResult {
        uint32_t retries = 0;
        vector<ResolveItems<ConstantResolutionItem>> leftover;
        vector<ResolveItems<PackageReference>> packageReferences;
    };

    static bool resolveConstantResolutionItems(const core::GlobalState &gs,
                                               vector<ResolveItems<ConstantResolutionItem>> &jobs,
                                               vector<ResolveItems<PackageReference>> &packageReferences,
                                               WorkerPool &workers) {
        if (jobs.empty()) {
            return false;
        }
        auto outputq = make_shared<BlockingBoundedQueue<ResolveConstantsWorkerResult>>(jobs.size());
        auto inputq = make_shared<ConcurrentBoundedQueue<ResolveItems<ConstantResolutionItem>>>(jobs.size());
        for (auto &job : jobs) {
            inputq->push(move(job), 1);
        }
        jobs.clear();

        workers.multiplexJob("resolveConstantsWorker", [inputq, outputq, &gs]() {
            ResolveConstantsWorkerResult workerResult;
            ResolveItems<ConstantResolutionItem> job(core::FileRef(), {});
            uint32_t processed = 0;
            for (auto result = inputq->try_pop(job); !result.done(); result = inputq->try_pop(job)) {
                if (result.gotItem()) {
                    processed++;
                    core::Context ictx(gs, core::Symbols::root(), job.file);
                    vector<PackageReference> fileReferences;
                    auto origSize = job.items.size();
                    erase_if(job.items, [&](ConstantResolutionItem &item) -> bool {
                        return resolveConstantJob(ictx, item, fileReferences);
                    });
                    workerResult.retries += origSize - job.items.size();
                    if (!fileReferences.empty()) {
                        workerResult.packageReferences.emplace_back(job.file, move(fileReferences));
                    }
                    if (!job.items.empty()) {
                        workerResult.leftover.emplace_back(move(job));
                    }
                }
            }
            if (processed > 0) {
                outputq->push(move(workerResult), processed);
            }
        });

        uint32_t retries = 0;
        ResolveConstantsWorkerResult threadResult;
        for (auto result = outputq->wait_pop_timed(threadResult, WorkerPool::BLOCK_INTERVAL(), gs.tracer());
             !result.done();
             result = outputq->wait_pop_timed(threadResult, WorkerPool::BLOCK_INTERVAL(), gs.tracer())) {
            if (result.gotItem()) {
                retries += threadResult.retries;
                jobs.insert(jobs.end(), make_move_iterator(threadResult.leftover.begin()),
                            make_move_iterator(threadResult.leftover.end()));
                packageReferences.insert(packageReferences.end(),
                                         make_move_iterator(threadResult.packageReferences.begin()),
                                         make_move_iterator(threadResult.packageReferences.end()));
            }
        }
        categoryCounterAdd("resolve.constants.nonancestor", "retry", retries);
        return retries > 0;
    }

    static bool resolveTypeAliasJob(core::MutableContext ctx, TypeAliasResolutionItem &job) {
        auto &rhs = *job.rhs;
        if (isFullyResolved(ctx, rhs)) {
            // this todo will be resolved during ResolveTypeMembersAndFieldsWalk below
            job.lhs.setResultType(ctx, core::make_type<core::ClassType>(core::Symbols::todo()));
            return true;
        }

        return false;
    }

    // A class alias makes the constants nested in the aliased class reachable through the alias's name, without naming
    // the aliased class. So a class alias of a package-private constant must be package-private too, or it would make
    // everything nested inside it public. (That's also why reference checks don't need to look past a scoped constant
    // literal's own result.)
    //
    // `private_constant` isn't enough, because an unscoped constant literal can still find a private constant, e.g.
    // through an ancestor.
    static void checkPackagePrivateClassAlias(core::MutableContext ctx, core::SymbolRef lhs, core::SymbolRef rhs) {
        auto rhsPkg = rhs.enclosingClass(ctx).data(ctx)->package;
        if (!rhsPkg.exists()) {
            return;
        }
        auto marker = packagePrivateMarker(ctx, rhs, rhsPkg);
        if (!marker.exists()) {
            return;
        }
        auto lhsPkg = lhs.enclosingClass(ctx).data(ctx)->package;
        if (lhsPkg == rhsPkg && packagePrivateMarker(ctx, lhs, lhsPkg).exists()) {
            return;
        }
        if (auto e = ctx.state.beginError(lhs.loc(ctx), core::errors::Packager::PublicAliasOfPackagePrivate)) {
            e.setHeader("`{}` is a public alias of package-private `{}`", lhs.show(ctx), rhs.show(ctx));
            e.addErrorLine(marker.loc(ctx), "`{}` is marked `{}` here", marker.show(ctx), "package_private!");
            e.addErrorNote("Mark the alias `{}` too, or reference `{}` directly", "package_private!", rhs.show(ctx));
        }
    }

    static bool resolveClassAliasJob(core::MutableContext ctx, ClassAliasResolutionItem &it) {
        auto rhsSym = it.rhs->symbol();
        if (!rhsSym.exists()) {
            return false;
        }

        if (rhsSym.isTypeAlias(ctx)) {
            if (auto e = ctx.beginError(it.rhs->loc(), core::errors::Resolver::ReassignsTypeAlias)) {
                e.setHeader("Reassigning a type alias is not allowed");
                e.addErrorLine(rhsSym.loc(ctx), "Originally defined here");
                auto rhsLoc = ctx.locAt(it.rhs->loc());
                if (rhsLoc.exists()) {
                    e.replaceWith("Declare as type alias", rhsLoc, "T.type_alias {{ {} }}", rhsLoc.source(ctx).value());
                }
            }
            it.lhs.setResultType(ctx, core::Types::untypedUntracked());
            return true;
        }

        if (rhsSym.dealias(ctx) != it.lhs) {
            it.lhs.setResultType(ctx, core::make_type<core::AliasType>(rhsSym));
            checkPackagePrivateClassAlias(ctx, it.lhs, rhsSym);
        } else {
            if (auto e = ctx.state.beginError(it.lhs.loc(ctx), core::errors::Resolver::RecursiveClassAlias)) {
                e.setHeader("Class alias aliases to itself");
            }
            it.lhs.setResultType(ctx, core::Types::untypedUntracked());
        }
        return true;
    }

    static void saveAncestorTypeForHashing(core::MutableContext ctx, const AncestorResolutionItem &item) {
        saveUnresolvedAncestorForHashing(ctx, item.klass, *item.ancestor);
    }

    static void saveUnresolvedAncestorForHashing(core::MutableContext ctx, core::ClassOrModuleRef klass,
                                                 const ast::ConstantLit &ancestor) {
        // For LSP, create a synthetic method <unresolved-ancestors> that has a return type containing a type
        // for every ancestor. When this return type changes, LSP takes the slow path (see
        // Symbol::methodShapeHash()).
        auto unresolvedPath = ancestor.fullUnresolvedPath(ctx);
        if (!unresolvedPath.has_value()) {
            return;
        }

        auto ancestorType =
            core::make_type<core::UnresolvedClassType>(unresolvedPath->first, move(unresolvedPath->second));

        auto uaSym = ctx.state.enterMethodSymbol(core::Loc::none(), klass, core::Names::unresolvedAncestors());

        // Add a fake block argument so that this method symbol passes sanity checks
        auto &arg = ctx.state.enterMethodParameter(core::Loc::none(), uaSym, core::Names::blkArg());
        arg.flags.isBlock = true;

        core::TypePtr resultType = uaSym.data(ctx)->resultType;
        if (!resultType) {
            uaSym.data(ctx)->resultType = core::make_type<core::TupleType>(vector<core::TypePtr>{ancestorType});
        } else if (auto tt = core::cast_type<core::TupleType>(resultType)) {
            tt->elems.push_back(ancestorType);
        } else {
            ENFORCE(false);
        }
    }

    static core::ClassOrModuleRef stubSymbolForAncestor(const AncestorResolutionItem &item) {
        if (item.isSuperclass) {
            return core::Symbols::StubSuperClass();
        }
        return core::Symbols::StubMixin();
    }

    static bool resolveAncestorJob(core::MutableContext ctx, AncestorResolutionItem &job,
                                   const UnorderedSet<core::ClassOrModuleRef> &suppressPayloadSuperclassRedefinitionFor,
                                   bool lastRun) {
        auto filePackage = ctx.state.packageDB().getPackageNameForFile(ctx.file);
        auto &filePackageInfo = ctx.state.packageDB().getPackageInfo(filePackage);
        if (!job.canModify.has_value()) {
            // Ownership is unchanged across fixed-point retries, so only check it once per job.
            job.canModify = filePackageInfo.canModifySymbol(ctx, job.klass);
        }
        auto canModify = *job.canModify;
        auto ancestorSym = job.ancestor->symbol();
        bool isTypeAlias = ancestorSym.exists() && ancestorSym.isTypeAlias(ctx);
        auto resolved = ancestorSym.exists() && !isTypeAlias ? ancestorSym.dealias(ctx) : core::SymbolRef();
        if (!ancestorSym.exists() || (!lastRun && !resolved.isClassOrModule())) {
            // Reserving a mixin slot also mutates the class. Do not modify an earlier stratum's class
            // even temporarily when package ownership will reject the mixin once its constant resolves.
            if (!lastRun && !isTypeAlias && !job.isSuperclass && !job.mixinIndex.has_value() &&
                canModify == core::packages::PackageInfo::CanModifyResult::CanModify) {
                // This is an include or extend. Add a placeholder to fill in later to preserve
                // ordering of mixins, unless an index is already set.
                job.mixinIndex = job.klass.data(ctx)->addMixinPlaceholder(ctx);
            }
            return false;
        }

        if (isTypeAlias) {
            if (auto e = ctx.beginError(job.ancestor->loc(), core::errors::Resolver::DynamicSuperclass)) {
                e.setHeader("Superclasses and mixins may not be type aliases");
            }
            resolved = stubSymbolForAncestor(job);
        }

        if (!resolved.isClassOrModule()) {
            if (auto e = ctx.beginError(job.ancestor->loc(), core::errors::Resolver::DynamicSuperclass)) {
                e.setHeader("Superclasses and mixins may only use class aliases like `{}`", "A = Integer");
            }
            resolved = stubSymbolForAncestor(job);
        }
        auto resolvedClass = resolved.asClassOrModuleRef();

        if (resolvedClass == job.klass) {
            if (auto e = ctx.beginError(job.ancestor->loc(), core::errors::Resolver::CircularDependency)) {
                e.setHeader("Circular dependency: `{}` is a parent of itself", job.klass.show(ctx));
                e.addErrorLine(resolvedClass.data(ctx)->loc(), "Class definition");
            }
            resolvedClass = stubSymbolForAncestor(job);
        } else if (resolvedClass.data(ctx)->derivesFrom(ctx, job.klass)) {
            if (auto e = ctx.beginError(job.ancestor->loc(), core::errors::Resolver::CircularDependency)) {
                e.setHeader("Circular dependency: `{}` and `{}` are declared as parents of each other",
                            job.klass.show(ctx), resolvedClass.show(ctx));
                e.addErrorLine(job.klass.data(ctx)->loc(), "One definition");
                e.addErrorLine(resolvedClass.data(ctx)->loc(), "Other definition");
            }
            resolvedClass = stubSymbolForAncestor(job);
        }

        bool ancestorPresent = true;
        if (job.isSuperclass) {
            switch (canModify) {
                // NOTE: we ignore the PackageSpec error here, as it's fine to set the superclass of something in the
                // package spec registry.
                case core::packages::PackageInfo::CanModifyResult::CanModify:
                case core::packages::PackageInfo::CanModifyResult::PackageSpec:
                    if (resolvedClass == core::Symbols::todo()) {
                        // No superclass specified
                        ancestorPresent = false;
                    } else if (!job.klass.data(ctx)->superClass().exists() ||
                               job.klass.data(ctx)->superClass() == core::Symbols::todo() ||
                               job.klass.data(ctx)->superClass() == resolvedClass) {
                        job.klass.data(ctx)->setSuperClass(resolvedClass);
                    } else {
                        if (!suppressPayloadSuperclassRedefinitionFor.contains(job.klass)) {
                            if (auto e = ctx.beginError(job.ancestor->loc(),
                                                        core::errors::Resolver::RedefinitionOfParents)) {
                                e.setHeader("Parent of class `{}` redefined from `{}` to `{}`", job.klass.show(ctx),
                                            job.klass.data(ctx)->superClass().show(ctx), resolvedClass.show(ctx));
                                auto fileIsPayload = ctx.file.data(ctx).isPayload();
                                auto klassDefinedInPayload =
                                    absl::c_any_of(job.klass.data(ctx)->locs(),
                                                   [&](auto &loc) { return loc.file().data(ctx).isPayload(); });
                                if (!fileIsPayload && klassDefinedInPayload) {
                                    e.addErrorLine(job.klass.data(ctx)->loc(), "Originally defined here");
                                    e.addErrorNote(
                                        "Pass `{}` at the command line or in the `{}` file to silence this error.\n"
                                        "    Only use this to work around Ruby or gem upgrade incompatibilities.",
                                        fmt::format("--suppress-payload-superclass-redefinition-for={}",
                                                    job.klass.show(ctx)),
                                        "sorbet/config");
                                }
                            }
                        }
                    }

                    break;

                case core::packages::PackageInfo::CanModifyResult::Subpackages:
                    if (auto e = ctx.beginError(job.ancestor->loc(), core::errors::Resolver::PackageNamespaceMixin)) {
                        auto attached = job.klass.data(ctx)->topAttachedClass(ctx);
                        filePackageInfo.explainSubpackageNamespaceError(
                            ctx, e, job.klass.show(ctx), "have a superclass", attached.data(ctx)->packageRegistryOwner,
                            attached.show(ctx), "remove the superclass");
                    }
                    break;

                case core::packages::PackageInfo::CanModifyResult::NotOwner:
                case core::packages::PackageInfo::CanModifyResult::UnpackagedSymbol:
                    if (auto e =
                            ctx.beginError(job.ancestor->loc(), core::errors::Resolver::ModifyingUnpackagedConstant)) {
                        e.setHeader("Superclasses may only be set on constants in the package that owns them");

                        e.addErrorLine(job.klass.data(ctx)->loc(), "Symbol originally defined here");

                        if (canModify == core::packages::PackageInfo::CanModifyResult::NotOwner) {
                            e.addErrorLine(filePackageInfo.declLoc(), "Package where the `{}` occurs",
                                           job.isInclude ? "include" : "extend");

                            auto &ownerPackage = ctx.state.packageDB().getPackageInfo(job.klass.data(ctx)->package);
                            ENFORCE(ownerPackage.exists());
                            e.addErrorLine(ownerPackage.declLoc(), "Package where `{}` is defined",
                                           job.klass.show(ctx));
                        } else {
                            e.addErrorLine(filePackageInfo.declLoc(), "Package defined here is not marked `{}`",
                                           "prelude!");
                            e.addErrorNote("`{}` is unpackaged, and may be reopened from a package marked `{}`",
                                           job.klass.show(ctx), "prelude!");
                        }
                    }
                    break;
            }
        } else {
            switch (canModify) {
                case core::packages::PackageInfo::CanModifyResult::CanModify:
                    if (!job.klass.data(ctx)->addMixin(ctx, resolvedClass, job.mixinIndex)) {
                        if (auto e = ctx.beginError(job.ancestor->loc(), core::errors::Resolver::IncludesNonModule)) {
                            e.setHeader("Only modules can be `{}`d, but `{}` is a class",
                                        job.isInclude ? "include" : "extend", resolvedClass.show(ctx));
                            e.addErrorLine(resolvedClass.data(ctx)->loc(), "`{}` defined as a class here",
                                           resolvedClass.show(ctx));
                        }
                    }
                    break;

                case core::packages::PackageInfo::CanModifyResult::PackageSpec:
                    if (auto e =
                            ctx.beginError(job.ancestor->loc(), core::errors::Resolver::InvalidPackageExpression)) {
                        e.setHeader("Invalid expression in package: `{}` is not allowed",
                                    job.isInclude ? "include" : "extend");

                        e.addErrorLine(job.klass.data(ctx)->loc(), "Package defined here");
                    }
                    break;

                case core::packages::PackageInfo::CanModifyResult::Subpackages:
                    if (auto e = ctx.beginError(job.ancestor->loc(), core::errors::Resolver::PackageNamespaceMixin)) {
                        auto attached = job.klass.data(ctx)->topAttachedClass(ctx);
                        filePackageInfo.explainSubpackageNamespaceError(
                            ctx, e, job.klass.show(ctx), "have ancestors", attached.data(ctx)->packageRegistryOwner,
                            attached.show(ctx), job.isInclude ? "remove the `include`" : "remove the `extend`");
                    }
                    break;

                case core::packages::PackageInfo::CanModifyResult::NotOwner:
                case core::packages::PackageInfo::CanModifyResult::UnpackagedSymbol:
                    if (auto e =
                            ctx.beginError(job.ancestor->loc(), core::errors::Resolver::ModifyingUnpackagedConstant)) {
                        e.setHeader("`{}` may only be used on constants in the package that owns them",
                                    job.isInclude ? "include" : "extend");

                        e.addErrorLine(job.klass.data(ctx)->loc(), "Symbol originally defined here");

                        if (canModify == core::packages::PackageInfo::CanModifyResult::NotOwner) {
                            e.addErrorLine(filePackageInfo.declLoc(), "Package where the `{}` occurs",
                                           job.isInclude ? "include" : "extend");

                            auto &ownerPackage = ctx.state.packageDB().getPackageInfo(job.klass.data(ctx)->package);
                            ENFORCE(ownerPackage.exists());
                            e.addErrorLine(ownerPackage.declLoc(), "Package where `{}` is defined",
                                           job.klass.show(ctx));
                        } else {
                            e.addErrorLine(filePackageInfo.declLoc(), "Package defined here is not marked `{}`",
                                           "prelude!");
                            e.addErrorNote("`{}` is unpackaged, and may be reopened from a package marked `{}`",
                                           job.klass.show(ctx), "prelude!");
                        }
                    }
                    break;
            }
        }

        if (ancestorPresent) {
            saveAncestorTypeForHashing(ctx, job);
        }
        return true;
    }

    static void resolveClassMethodsJob(core::GlobalState &gs, const ClassMethodsResolutionItem &todo) {
        auto owner = todo.owner;
        auto send = todo.send;
        if (!owner.isClassOrModule() || !owner.asClassOrModuleRef().data(gs)->isModule()) {
            if (auto e =
                    gs.beginError(core::Loc(todo.file, send->loc), core::errors::Resolver::InvalidMixinDeclaration)) {
                e.setHeader("`{}` can only be declared inside a module, not a class", send->fun.show(gs));
            }
            return;
        }

        auto ownerKlass = owner.asClassOrModuleRef();
        const auto numPosArgs = send->numPosArgs();
        if (numPosArgs == 0) {
            // The arity mismatch error will be emitted later by infer.
            return;
        }

        for (auto i = 0; i < numPosArgs; ++i) {
            auto &arg = send->getPosArg(i);
            if (arg.isSelfReference()) {
                auto recv = ast::cast_tree<ast::ConstantLit>(send->recv);
                if (recv != nullptr && recv->symbol() == core::Symbols::Magic()) {
                    // This is the first argument of a Magic.mixes_in_class_methods() call
                    continue;
                }
            }

            auto id = ast::cast_tree<ast::ConstantLit>(arg);

            if (id == nullptr || !id->symbol().exists()) {
                if (auto e = gs.beginError(core::Loc(todo.file, send->loc),
                                           core::errors::Resolver::InvalidMixinDeclaration)) {
                    e.setHeader("Argument to `{}` must be statically resolvable to a module", send->fun.show(gs));
                }
                continue;
            }

            auto idLoc = core::Loc(todo.file, id->loc());
            if (!id->symbol().isClassOrModule()) {
                if (auto e = gs.beginError(idLoc, core::errors::Resolver::InvalidMixinDeclaration)) {
                    e.setHeader("Argument to `{}` must be statically resolvable to a module", send->fun.show(gs));
                }
                continue;
            }
            auto idSymbol = id->symbol().asClassOrModuleRef();
            if (!idSymbol.data(gs)->isDeclared()) {
                if (auto e = gs.beginError(idLoc, core::errors::Resolver::InvalidMixinDeclaration)) {
                    e.setHeader("`{}` is declared implicitly, but must be defined as a `{}` explicitly",
                                id->symbol().show(gs), "module");
                    e.addErrorLine(idSymbol.data(gs)->loc(), "Defined implicitly here");
                    e.addErrorNote("`{}` has the potential to be a `{}`, which is not allowed with `{}`",
                                   idSymbol.show(gs), "class", send->fun.show(gs));
                }
                continue;
            }
            if (idSymbol.data(gs)->isClass()) {
                if (auto e = gs.beginError(idLoc, core::errors::Resolver::InvalidMixinDeclaration)) {
                    e.setHeader("`{}` is a class, not a module; Only modules may be mixins", idSymbol.show(gs));
                }
                continue;
            }
            if (id->symbol() == owner) {
                if (auto e = gs.beginError(idLoc, core::errors::Resolver::InvalidMixinDeclaration)) {
                    e.setHeader("Must not pass your self to `{}`", send->fun.show(gs));
                }
                continue;
            }

            // For `mixes_in_class_methods(CM)`, require that `CM` is sealed if the enclosing module is sealed.
            if (idSymbol.data(gs)->flags.isSealed && !todo.file.data(gs).isRBI() &&
                !sealedInSameFile(gs, ownerKlass, idSymbol)) {
                if (auto e = gs.beginError(idLoc, core::errors::Resolver::SealedAncestor)) {
                    e.setHeader("`{}` is sealed, so `{}` must be sealed in the same file to pass it to `{}`",
                                idSymbol.show(gs), ownerKlass.show(gs), send->fun.show(gs));
                    for (auto loc : idSymbol.data(gs)->sealedLocs(gs)) {
                        e.addErrorLine(loc, "`{}` was marked sealed here", idSymbol.show(gs));
                    }
                    if (ownerKlass.data(gs)->flags.isSealed) {
                        for (auto loc : ownerKlass.data(gs)->sealedLocs(gs)) {
                            e.addErrorLine(loc, "`{}` was marked sealed here", ownerKlass.show(gs));
                        }
                    }
                }
            }

            // Get the fake property holding the mixes
            auto mixMethod = ownerKlass.data(gs)->findMethod(gs, core::Names::mixedInClassMethods());
            auto loc = core::Loc{todo.file, send->loc};
            if (!mixMethod.exists()) {
                // We never stored a mixin in this symbol
                // Create a the fake property that will hold the mixed in modules
                mixMethod = gs.enterMethodSymbol(loc, ownerKlass, core::Names::mixedInClassMethods());

                mixMethod.data(gs)->resultType = core::make_type<core::TupleType>(vector<core::TypePtr>{});

                // Create a dummy block argument to satisfy sanitycheck during GlobalState::expandNames
                auto &arg = gs.enterMethodParameter(core::Loc::none(), mixMethod, core::Names::blkArg());
                arg.flags.isBlock = true;
            } else {
                mixMethod.data(gs)->addLoc(gs, loc);
            }

            auto type = core::make_type<core::ClassType>(idSymbol);
            auto &elems = (core::cast_type<core::TupleType>(mixMethod.data(gs)->resultType))->elems;
            // Make sure we are not adding existing symbols to our tuple
            if (!absl::c_contains(elems, type)) {
                elems.emplace_back(type);
            }
        }
    }

    // A file's hash is computed by resolving that file in isolation, where a module defined in another file will not
    // resolve, so `resolveClassMethodsJob` will not enter <mixed-in-class-methods>. Record those arguments like
    // unresolved ancestors, so that adding or changing them changes the file's hash. This has to run after
    // constantResolutionFailed, which stubs the unresolved constants.
    static void saveClassMethodsForHashing(core::GlobalState &gs, const ClassMethodsResolutionItem &todo) {
        if (!todo.owner.isClassOrModule()) {
            // e.g., a call inside a method body. resolveClassMethodsJob reports an error for this.
            return;
        }

        auto ownerKlass = todo.owner.asClassOrModuleRef();
        core::MutableContext ctx(gs, ownerKlass, todo.file);
        const auto numPosArgs = todo.send->numPosArgs();
        for (auto i = 0; i < numPosArgs; ++i) {
            if (auto id = ast::cast_tree<ast::ConstantLit>(todo.send->getPosArg(i))) {
                saveUnresolvedAncestorForHashing(ctx, ownerKlass, *id);
            }
        }
    }

    // Like saveClassMethodsForHashing, but for the argument of `requires_ancestor { X }` or
    // `requires_ancestor { T.class_of(X) }`.
    static void saveRequiredAncestorForHashing(core::GlobalState &gs, const RequireAncestorResolutionItem &todo) {
        auto *block = todo.send->block();
        if (block == nullptr || todo.send->numPosArgs() > 0) {
            return;
        }

        auto id = ast::cast_tree<ast::ConstantLit>(block->body);
        if (id == nullptr && isTClassOf(block->body)) {
            auto &send = ast::cast_tree_nonnull<ast::Send>(block->body);
            if (send.numPosArgs() == 1) {
                id = ast::cast_tree<ast::ConstantLit>(send.getPosArg(0));
            }
        }
        if (id == nullptr) {
            return;
        }

        core::MutableContext ctx(gs, todo.owner, todo.file);
        saveUnresolvedAncestorForHashing(ctx, todo.owner, *id);
    }

    static void resolveRequiredAncestorsJob(core::GlobalState &gs, const RequireAncestorResolutionItem &todo) {
        auto owner = todo.owner;
        auto send = todo.send;
        auto loc = core::Loc(todo.file, send->loc);

        if (!owner.data(gs)->isModule() && !owner.data(gs)->flags.isAbstract) {
            if (auto e = gs.beginError(loc, core::errors::Resolver::InvalidRequiredAncestor)) {
                e.setHeader("`{}` can only be declared inside a module or an abstract class", send->fun.show(gs));
            }
            return;
        }

        auto *block = send->block();

        if (send->numPosArgs() > 0) {
            if (auto e = gs.beginError(loc, core::errors::Resolver::InvalidRequiredAncestor)) {
                e.setHeader("`{}` only accepts a block", send->fun.show(gs));
                e.addErrorNote("Use {} to auto-correct using the new syntax",
                               "--isolate-error-code 5062 -a --typed true");

                if (block != nullptr) {
                    return;
                }

                string replacement = "";
                int indent = core::Loc::pos2Detail(todo.file.data(gs), send->loc.beginPos()).column - 1;
                int index = 1;
                const auto numPosArgs = send->numPosArgs();
                for (auto i = 0; i < numPosArgs; ++i) {
                    auto &arg = send->getPosArg(i);
                    auto argLoc = core::Loc(todo.file, arg.loc());
                    replacement += fmt::format("{:{}}{} {{ {} }}{}", "", index == 1 ? 0 : indent, send->fun.show(gs),
                                               argLoc.source(gs).value(), index < numPosArgs ? "\n" : "");
                    index += 1;
                }
                e.addAutocorrect(
                    core::AutocorrectSuggestion{fmt::format("Replace `{}` with `{}`", send->fun.show(gs), replacement),
                                                {core::AutocorrectSuggestion::Edit{loc, replacement}}});
            }
            return;
        }

        if (block == nullptr) {
            return; // The sig mismatch error will be emitted later by infer.
        }

        ENFORCE(block->body);

        auto blockLoc = core::Loc(todo.file, block->body.loc());
        core::ClassOrModuleRef symbol = core::Symbols::StubModule();

        if (auto constant = ast::cast_tree<ast::ConstantLit>(block->body)) {
            auto sym = constant->symbol();
            if (sym.exists() && sym.isClassOrModule()) {
                symbol = sym.asClassOrModuleRef();
            }
        } else if (isTClassOf(block->body)) {
            send = ast::cast_tree<ast::Send>(block->body);

            ENFORCE(send);

            if (send->numPosArgs() == 1) {
                if (auto argClass = ast::cast_tree<ast::ConstantLit>(send->getPosArg(0))) {
                    auto argClassSym = argClass->symbol();
                    if (argClassSym.exists() && argClassSym.isClassOrModule()) {
                        if (argClassSym == owner) {
                            if (auto e = gs.beginError(blockLoc, core::errors::Resolver::InvalidRequiredAncestor)) {
                                e.setHeader("Must not pass yourself to `{}` inside of `requires_ancestor`",
                                            send->fun.show(gs));
                            }
                            return;
                        }

                        symbol = argClassSym.asClassOrModuleRef().data(gs)->lookupSingletonClass(gs);
                    }
                }
            }
        } else if (isGenericType(block->body)) {
            if (auto e = gs.beginError(blockLoc, core::errors::Resolver::UnsatisfiableRequiredAncestor)) {
                e.setHeader("`{}` can't require generic ancestor (unsupported)", owner.show(gs));
            }

            return;
        }

        if (symbol == core::Symbols::StubModule()) {
            if (auto e = gs.beginError(blockLoc, core::errors::Resolver::InvalidRequiredAncestor)) {
                e.setHeader("Argument to `{}` must be statically resolvable to a class or a module",
                            send->fun.show(gs));
            }
            return;
        }

        if (symbol == owner) {
            if (auto e = gs.beginError(blockLoc, core::errors::Resolver::InvalidRequiredAncestor)) {
                e.setHeader("Must not pass yourself to `{}`", send->fun.show(gs));
            }
            return;
        }
        owner.data(gs)->recordRequiredAncestor(gs, symbol, blockLoc);
    }

    void transformAncestor(core::Context ctx, core::ClassOrModuleRef klass, ast::ExpressionPtr &ancestor,
                           bool isInclude, bool isSuperclass = false) {
        if (ast::isa_tree<ast::UnresolvedConstantLit>(ancestor)) {
            auto scopeTmp = nesting_;
            if (isSuperclass) {
                nesting_ = nesting_->parent;
            }
            auto inMixinAncestorTmp = this->inMixinAncestor_;
            this->inMixinAncestor_ = !isSuperclass;
            postTransformUnresolvedConstantLit(ctx, ancestor);
            this->inMixinAncestor_ = inMixinAncestorTmp;
            nesting_ = scopeTmp;
        }
        AncestorResolutionItem job;
        job.klass = klass;
        job.isSuperclass = isSuperclass;
        job.isInclude = isInclude;

        if (auto cnst = ast::cast_tree<ast::ConstantLit>(ancestor)) {
            auto sym = cnst->symbol();
            if (sym.exists() && sym.isTypeAlias(ctx)) {
                if (auto e = ctx.beginError(cnst->loc(), core::errors::Resolver::DynamicSuperclass)) {
                    e.setHeader("Superclasses and mixins may not be type aliases");
                }
                return;
            }
            ENFORCE(sym.exists() || ast::isa_tree<ast::ConstantLit>(cnst->original()->scope) ||
                    ast::isa_tree<ast::EmptyTree>(cnst->original()->scope));
            if (isSuperclass && sym == core::Symbols::todo()) {
                // This is the case where the superclass is empty, for example: `class A; end`
                return;
            }
            job.ancestor = cnst;
        } else if (ancestor.isSelfReference()) {
            auto loc = ancestor.loc();
            auto enclosingClass = ctx.owner.enclosingClass(ctx);
            auto nw = ast::MK::UnresolvedConstant(loc, std::move(ancestor), enclosingClass.data(ctx)->name);
            auto out =
                ast::make_expression<ast::ConstantLit>(enclosingClass, nw.toUnique<ast::UnresolvedConstantLit>());
            job.ancestor = ast::cast_tree<ast::ConstantLit>(out);
            ancestor = std::move(out);
        } else if (ast::isa_tree<ast::EmptyTree>(ancestor)) {
            return;
        } else {
            ENFORCE(false, "Namer should have not allowed this");
        }

        todoAncestors_.emplace_back(std::move(job));
    }

    struct PackageCursorState {
        core::ClassOrModuleRef cursor;
        PackageCursorPosition position = PackageCursorPosition::None;
    };

    static PackageCursorState advancePackageCursor(core::Context ctx, PackageCursorState state, core::NameRef name) {
        if (!state.cursor.exists()) {
            return {};
        }
        auto member = state.cursor.data(ctx)->findMemberNoDealias(name);
        if (member.exists() && member.isClassOrModule()) {
            state.cursor = member.asClassOrModuleRef();
            state.position = cursorIsPackage(ctx, state.cursor) ? PackageCursorPosition::PackageBoundary
                                                                : PackageCursorPosition::NamespacePrefix;
            return state;
        }
        // Once a path has reached a package, all non-package descendants remain owned by that package.
        if (cursorIsPackage(ctx, state.cursor)) {
            state.position = PackageCursorPosition::PackageMember;
            return state;
        }
        return {};
    }

    static PackageCursorState cursorForSymbol(core::Context ctx, core::SymbolRef symbol) {
        if (!shouldCheckPackage(ctx) || !symbol.exists() || symbol == core::Symbols::todo()) {
            return {};
        }
        auto enclosing = symbol.enclosingClass(ctx);
        auto cursor = enclosing.data(ctx)->packageRegistryOwner;
        if (!cursor.exists()) {
            return {};
        }
        auto position = PackageCursorPosition::NamespacePrefix;
        if (cursorIsPackage(ctx, cursor)) {
            position = enclosing.data(ctx)->isPackageNamespace() ? PackageCursorPosition::PackageBoundary
                                                                 : PackageCursorPosition::PackageMember;
        }
        return {cursor, position};
    }

    static PackageCursorState cursorForBareConstant(core::Context ctx, const Nesting *nesting, core::NameRef name) {
        if (!shouldCheckPackage(ctx)) {
            return {};
        }
        for (auto scope = nesting; scope != nullptr; scope = scope->parent.get()) {
            if (!scope->scope.isClassOrModule()) {
                continue;
            }
            auto cursor = scope->scope.asClassOrModuleRef().data(ctx)->packageRegistryOwner;
            if (!cursor.exists()) {
                continue;
            }
            auto member = cursor.data(ctx)->findMemberNoDealias(name);
            if (member.exists() && member.isClassOrModule()) {
                auto result = member.asClassOrModuleRef();
                auto position = cursorIsPackage(ctx, result) ? PackageCursorPosition::PackageBoundary
                                                             : PackageCursorPosition::NamespacePrefix;
                return {result, position};
            }
        }
        return advancePackageCursor(ctx, {core::Symbols::PackageSpecRegistry()}, name);
    }

    PackageCursorState walkUnresolvedConstantLit(core::Context ctx, ast::ExpressionPtr &tree) {
        struct Walker {
            core::Context ctx;
            ResolveConstantsWalk &resolver;
            PackageCursorState cursor;
            bool scopeWasEmpty;

            ast::ExpressionPtr onRoot(ast::ExpressionPtr root) {
                scopeWasEmpty = ast::isa_tree<ast::EmptyTree>(root);
                if (scopeWasEmpty) {
                    cursor = {};
                } else if (auto lit = ast::cast_tree<ast::ConstantLit>(root)) {
                    cursor = cursorForSymbol(ctx, lit->symbol());
                } else {
                    // Uncommon case. Will result in "Dynamic constant references are not allowed" eventually.
                    // Still want to do our best to recover (for e.g., LSP queries)
                    ast::TreeWalk::apply(ctx, resolver, root);
                    cursor = {};
                }
                return root;
            }

            ast::ExpressionPtr onPart(std::unique_ptr<ast::UnresolvedConstantLit> original, bool isOutermost) {
                auto name = original->cnst;
                auto out = ast::make_expression<ast::ConstantLit>(core::Symbols::noSymbol(), std::move(original));
                auto constant = ast::cast_tree<ast::ConstantLit>(out);

                if (scopeWasEmpty) {
                    cursor = cursorForBareConstant(ctx, resolver.nesting_.get(), name);
                } else {
                    cursor = advancePackageCursor(ctx, cursor, name);
                }
                scopeWasEmpty = false;

                ConstantResolutionItem job{
                    resolver.nesting_, constant, cursor.cursor, isOutermost, cursor.position,
                };
                job.isMixinAncestor = resolver.inMixinAncestor_;
                auto resolved = resolveConstantJob(ctx, job, resolver.packageReferences_);
                if (resolved) {
                    categoryCounterInc("resolve.constants.nonancestor", "firstpass");
                    // Once a symbol is resolved, we can just use the cursor of that symbol
                    // (even if empty, i.e. "unpackaged"), rather than having to guess.
                    cursor = cursorForSymbol(ctx, constant->symbol());
                    if (resolver.loadTimeScope() && (!constant->symbol().isClassOrModule() ||
                                                     constant->symbol().asClassOrModuleRef().data(ctx)->isDeclared())) {
                        // While Sorbet treats class A::B; end like an implicit definition of A, it's actually a
                        // reference of A--Ruby will require a proper definition of A elsewhere. Long term,
                        // Sorbet should be taught to emit errors when these references are not actually defined,
                        // matching Ruby's behavior. Then the reference order checks will be able to check all
                        // references against their definitions, and not limit them to only isDeclared symbols here.

                        // (Historically, Stripe's custom autoloader used static analysis to predeclare these
                        // intermediate namespaces, so they would always be defined at the right time. As Stripe's
                        // codebase moves away from this legacy autoloader, it will be easier to introduce such
                        // changes into Sorbet.)
                        if (!job.isMixinAncestor) {
                            checkReferenceOrder(ctx, constant->symbol(), *constant->original(),
                                                resolver.firstDefinitionLocs);
                        }
                    }
                } else {
                    resolver.todo_.emplace_back(std::move(job));
                }
                return out;
            }
        } walker{ctx, *this, {}, false};

        tree = ast::UnresolvedConstantLit::foldOwned(std::move(tree), walker);
        return walker.cursor;
    }

public:
    ResolveConstantsWalk() : nesting_(nullptr), loadScopeDepth_(0) {}

    void preTransformMethodDef(core::Context ctx, ast::ExpressionPtr &tree) {
        ENFORCE(loadScopeDepth_ >= 0);
        loadScopeDepth_++;
    }

    void postTransformMethodDef(core::Context ctx, ast::ExpressionPtr &tree) {
        ENFORCE(loadScopeDepth_ > 0);
        loadScopeDepth_--;
    }

    void preTransformBlock(core::Context ctx, ast::ExpressionPtr &tree) {
        ENFORCE(loadScopeDepth_ >= 0);
        loadScopeDepth_++;
    }

    void postTransformBlock(core::Context ctx, ast::ExpressionPtr &tree) {
        ENFORCE(loadScopeDepth_ > 0);
        loadScopeDepth_--;
    }

    void postTransformUnresolvedConstantLit(core::Context ctx, ast::ExpressionPtr &tree) {
        this->nesting_->runtimeResolutionPresent = true;
        walkUnresolvedConstantLit(ctx, tree);
    }

    // Enforces that a file owned by a package may only open the scope of symbols that it owns (or imports).
    // This is called for all nesting scopes that contain constant references that would trigger constant
    // resolution.
    //
    // This restriction on the scopes opened is to ensure that we only allow constant resolution to happen
    // in nesting scopes that we know we've seen all constant definitions for already. For unpackaged code
    // this is trivially true, but for packaged code we may be processing packages incrementally, and
    // reopening the symbols defined by a parent package might lead to incorrect resolution in the case that
    // the parent package is processed after the subpackage.
    void checkScopePackage(core::Context ctx, core::ClassOrModuleRef scopeKlass, core::LocOffsets declLoc) {
        if (scopeKlass == core::Symbols::root()) {
            return;
        }

        // Package specs already require a single top-level declaration. Namer reports unpackaged
        // source files and isolates their definitions, so neither needs a scope check here.
        auto package = ctx.state.packageDB().getPackageForSourceFile(ctx.state, ctx.file);
        if (package == nullptr) {
            return;
        }
        const auto &curPkg = *package;

        switch (curPkg.canOpenScope(ctx, scopeKlass)) {
            case core::packages::PackageInfo::CanOpenScopeResult::CanOpen:
                return;

            case core::packages::PackageInfo::CanOpenScopeResult::NotImported: {
                if (auto e = ctx.beginError(declLoc, core::errors::Resolver::PackageScopeViolation)) {
                    auto scopePkgName = scopeKlass.data(ctx)->package;
                    const auto &scopePkg = ctx.state.packageDB().getPackageInfo(scopePkgName);

                    auto scopeName = scopePkg.show(ctx);
                    auto curName = curPkg.show(ctx);

                    e.setHeader("Package `{}` may not open `{}`", curName, scopeKlass.show(ctx));
                    e.addErrorLine(scopePkg.declLoc(), "Owning package");
                    e.addErrorLine(curPkg.declLoc(), "Referencing package");

                    if (isStrictPackagePrefix(ctx, scopePkgName, curPkg.mangledName())) {
                        e.addErrorNote("Either `import {}` in `{}`'s `__package.rb`, or change this file's top-level "
                                       "constant to match `{}`.",
                                       scopeName, curName, curName);

                        if (auto suggestion = curPkg.addImport(ctx, scopePkg)) {
                            // TODO(trevor) how does this interact with gen-packages mode, do we need to add a
                            // `trackPackageReference` call here?
                            e.addAutocorrect(std::move(*suggestion));
                        }
                    } else {
                        e.addErrorNote("Please change this file's top-level constant to match `{}`.", curName);
                    }
                }
                return;
            }
        }
    }

    void preTransformClassDef(core::Context ctx, ast::ExpressionPtr &tree) {
        auto &original = ast::cast_tree_nonnull<ast::ClassDef>(tree);
        auto sym = original.symbol;

        // Populate local first definitions table for out-of-order reference checking.
        // We only do this when we know we're going to need to consult the first definition loc and
        // we know the information in the symbol table is insufficient. This avoids redundant memory
        // storage overhead.
        //
        // In particular, `firstDefinitionLocs` does not store anything if this symbol is defined in
        // more than one non-RBI file or if it's only defined once in this file.
        // Otherwise, it stores the loc of the first definition of the symbol in this file.
        if (!ctx.file.data(ctx).isRBI() && loadScopeDepth_ == 0 && sym.isOnlyDefinedInFile(ctx.state, ctx.file)) {
            auto defLoc = sym.data(ctx)->loc();

            if (!defLoc.file().data(ctx).isRBI()) {
                ENFORCE(defLoc.file() == ctx.file);
                auto declLoc = original.declLoc;

                if (defLoc.beginPos() > declLoc.endPos()) {
                    // When this condition is met, it means the file has multiple definitions of the symbol.
                    // If the insert succeeds below, the current definition is the first one.
                    // We need to use the first def for out-of-order checking, since any
                    // reference *before* the first def will be out of order.
                    firstDefinitionLocs.insert(make_pair(sym, declLoc));
                }
            }
        }

        nesting_ = make_unique<Nesting>(ctx, move(nesting_), sym);
    }

    void postTransformClassDef(core::Context ctx, ast::ExpressionPtr &tree) {
        auto &original = ast::cast_tree_nonnull<ast::ClassDef>(tree);

        auto klass = original.symbol;

        bool isInclude = true;
        for (auto &ancst : original.ancestors) {
            bool isSuperclass = (original.flags.kind == ast::ClassDef::Kind::Class &&
                                 &ancst == &original.ancestors.front() && !klass.data(ctx)->isSingletonClass(ctx));
            transformAncestor(isSuperclass ? ctx : ctx.withOwner(klass), klass, ancst, isInclude, isSuperclass);
        }

        auto singleton = klass.data(ctx)->lookupSingletonClass(ctx);
        isInclude = false;
        for (auto &ancst : original.singletonAncestors) {
            ENFORCE(singleton.exists());
            transformAncestor(ctx.withOwner(klass), singleton, ancst, isInclude);
        }

        checkAmbiguousDefinition(ctx, nesting_->scope, nesting_->parent.get(), original.declLoc);

        // Check the name we're introducing for a scope, as that counts for requiring a package namespace
        // opening check in the parent scope.
        if (auto name = ast::cast_tree<ast::ConstantLit>(original.name)) {
            if (!ast::isa_tree<ast::EmptyTree>(name->original()->scope) && nesting_->parent != nullptr) {
                nesting_->parent->runtimeResolutionPresent = true;
            }
        }

        if (this->nesting_->runtimeResolutionPresent) {
            // Propagate the flag to the parent scope, ensuring that we check it as well during the corresponding call
            // to `postTransformClassDef`.
            if (auto &parent = this->nesting_->parent) {
                parent->runtimeResolutionPresent = true;
            }
            checkScopePackage(ctx, klass, original.declLoc);
        }

        nesting_ = nesting_->parent;
    }

    void checkAmbiguousDefinition(core::Context ctx, core::SymbolRef curSym, const Nesting *curNesting,
                                  core::LocOffsets loc) {
        if (!ctx.state.shouldReportErrorOn(ctx.file, core::errors::Resolver::AmbiguousDefinitionError)) {
            // no need to check if suppressed
            return;
        }

        if (ctx.file.data(ctx).isPackage(ctx)) {
            // no need to check package files
            return;
        }

        if (curSym == core::Symbols::root()) {
            // no need to check <root> def itself
            return;
        }

        // Can't be ambiguous if current definition is single-part, don't check in this case.
        const core::SymbolRef curOwner = curSym.owner(ctx);
        if (curOwner == curNesting->scope) {
            return;
        }

        const auto ambigDef = findAnyDefinitionAmbiguousWithCurrent(ctx, curSym, curNesting);
        if (!ambigDef.exists()) {
            return;
        }

        if (auto e = ctx.beginError(loc, core::errors::Resolver::AmbiguousDefinitionError)) {
            auto name = curSym.name(ctx).show(ctx);
            auto isPossiblyAmbiguous =
                ambigDef.isClassOrModule() && ambigDef.asClassOrModuleRef().isPackageSpecSymbol(ctx.state);
            e.setHeader("Definition of `{}` is {}ambiguous", name, isPossiblyAmbiguous ? "possibly " : "");
            auto owner = curSym.owner(ctx);
            auto option1 = fmt::format("{}::{}", owner.show(ctx), name);
            auto option2 = fmt::format("{}::{}", ambigDef.show(ctx), name);
            if (isPossiblyAmbiguous) {
                e.addErrorLine(owner.loc(ctx), "Could define `{}`", option1);
                e.addErrorLine(ambigDef.loc(ctx), "Or could define `{}`, which belongs to another package", option2);
                e.addErrorNote("The relevant package is not imported, so its contents are unknown");
            } else {
                e.addErrorLine(owner.loc(ctx), "Could mean `{}` if nested under here", option1);
                e.addErrorLine(ambigDef.loc(ctx), "Or could mean `{}` if nested under here", option2);
            }
        }
    }

    const core::SymbolRef findAnyDefinitionAmbiguousWithCurrent(core::Context ctx, core::SymbolRef curSym,
                                                                const Nesting *curNesting) {
        const core::SymbolRef defaultSymbol;
        if (curNesting == nullptr || curNesting->scope == core::Symbols::root()) {
            // can't be ambiguous if nested directly under root scope
            return defaultSymbol;
        }

        // find preceding symbol for current def
        core::SymbolRef lastSym;
        while (curSym != curNesting->scope && curSym.exists() && curSym != core::Symbols::root()) {
            lastSym = curSym;
            curSym = curSym.owner(ctx);
        }

        if (!curSym.exists() || (curSym.exists() && curSym == core::Symbols::root())) {
            // preceding symbol cannot be ambiguous in these cases
            return defaultSymbol;
        }
        auto precedingSymForCurDef = lastSym;

        if (!precedingSymForCurDef.isClassOrModule()) {
            // only proceed if preceding symbol is a class or module
            return defaultSymbol;
        }

        const auto &precedingSymKlass = precedingSymForCurDef.asClassOrModuleRef().data(ctx);
        if (precedingSymKlass->isDeclared()) {
            // Not a filler def, but a real def
            return defaultSymbol;
        }

        // preceding symbol for current def is a filler
        core::NameRef filler = precedingSymForCurDef.name(ctx);

        // Look for filler name in all nestings above current nesting.
        auto *searchNesting = curNesting->parent.get();
        while (searchNesting != nullptr) {
            if (searchNesting->scope.isClassOrModule()) {
                auto scopeSym = searchNesting->scope.asClassOrModuleRef().data(ctx);
                const auto ambigDef = scopeSym->findMember(ctx, filler);
                if (ambigDef.exists()) {
                    // Filler name found! Definition is ambiguous.
                    return ambigDef;
                }

                // Namespaces defined by packages in later strata have not been entered into the
                // symbol table yet, so we have to consult the package registry to check for
                // possible ambiguous definitions with those packages.
                auto registryScope = scopeSym->packageRegistryOwner;
                if (shouldCheckPackage(ctx) && registryScope.exists()) {
                    auto registryMember = registryScope.data(ctx)->findMemberNoDealias(filler);
                    if (registryMember.exists() && registryMember.isClassOrModule()) {
                        auto registryNamespace = registryMember.asClassOrModuleRef();
                        auto packageName = core::packages::MangledName(registryNamespace);
                        auto isPackage = cursorIsPackage(ctx, registryNamespace);
                        auto isAvailablePackage = isPackage && canReferencePackage(ctx, packageName);
                        auto isAvailablePackagePrefix = isStrictPrefixOfAvailablePackage(ctx, packageName);
                        if (!isAvailablePackage && !isAvailablePackagePrefix) {
                            // This namespace might exist at runtime, making the scoped definition ambiguous.
                            return registryMember;
                        }
                    }
                }
            }

            searchNesting = searchNesting->parent.get();
        }

        return defaultSymbol;
    }

    void postTransformAssign(core::Context ctx, ast::ExpressionPtr &tree) {
        auto &asgn = ast::cast_tree_nonnull<ast::Assign>(tree);

        auto id = ast::cast_tree<ast::ConstantLit>(asgn.lhs);
        if (id == nullptr || !id->symbol().isStaticField(ctx)) {
            return;
        }

        // Populate local first definitions table for out-of-order reference checking.
        // We only do this when we know we're going to need to consult the first definition loc and
        // we know the information in the symbol table is insufficient. This avoids redundant memory
        // storage overhead.
        //
        // In particular, `firstDefinitionLocs` does not store anything if this symbol is defined in
        // more than one non-RBI file or if it's only defined once in this file.
        // Otherwise, it stores the loc of the first definition of the symbol in this file.
        if (!ctx.file.data(ctx).isRBI() && this->loadTimeScope() &&
            id->symbol().isOnlyDefinedInFile(ctx.state, ctx.file)) {
            auto defLoc = id->symbol().loc(ctx);

            if (!defLoc.file().data(ctx).isRBI()) {
                ENFORCE(defLoc.file() == ctx.file);
                auto declLoc = asgn.loc;

                if (defLoc.beginPos() > declLoc.endPos()) {
                    // When this condition is met, it means the file has multiple definitions of the symbol.
                    // If the insert succeeds below, the current definition is the first one.
                    // We need to use the first def for out-of-order checking, since any
                    // reference *before* the first def will be out of order.
                    firstDefinitionLocs.insert(make_pair(id->symbol(), declLoc));
                }
            }
        }

        auto send = ast::cast_tree<ast::Send>(asgn.rhs);
        if (send != nullptr) {
            // Unwrap .checked(:sym) to find T.type_alias { ... }.checked(:sym)
            if (send->fun == core::Names::checked() && send->numPosArgs() == 1 &&
                ast::isa_tree<ast::Literal>(send->getPosArg(0))) {
                if (auto inner = ast::cast_tree<ast::Send>(send->recv)) {
                    send = inner;
                }
            }
            if (send->fun == core::Names::typeAlias()) {
                if (!send->hasBlock()) {
                    // if we have an invalid (i.e. nullary) call to TypeAlias, then we'll treat it as a type alias for
                    // Untyped and report an error here: otherwise, we end up in a state at the end of constant
                    // resolution that won't match our expected invariants (and in fact will fail our sanity checks)
                    // auto temporaryUntyped = ast::MK::Untyped(asgn->lhs.get()->loc);
                    auto temporaryUntyped = ast::MK::Block0(asgn.lhs.loc(), ast::MK::Untyped(asgn.lhs.loc()));
                    send->setBlock(std::move(temporaryUntyped), ast::Send::BlockType::Present);

                    // because we're synthesizing a fake "untyped" here and actually adding it to the AST, we won't
                    // report an arity mismatch for `T.untyped` in the future, so report the arity mismatch now
                    if (auto e = ctx.beginError(send->loc, core::errors::Resolver::InvalidTypeAlias)) {
                        e.setHeader("No block given to `{}`", "T.type_alias");
                        CorrectTypeAlias::eagerToLazy(ctx, e, send);
                    }
                }
                auto *block = send->block();
                this->todoTypeAliases_.emplace_back(id->symbol(), ctx.file, &block->body);

                // We also enter a ResolutionItem for the lhs of a type alias so even if the type alias isn't used,
                // we'll still emit a warning when the rhs of a type alias doesn't resolve.
                this->todo_.emplace_back(nesting_, id);
                return;
            }
        }

        checkAmbiguousDefinition(ctx, id->symbol(), nesting_.get(), asgn.loc);

        auto rhs = ast::cast_tree<ast::ConstantLit>(asgn.rhs);
        if (rhs == nullptr) {
            return;
        }

        // TODO(perf) currently, by construction the last item in resolve todo list is the one this alias depends on
        // We may be able to get some perf by using this
        this->todoClassAliases_.emplace_back(id->symbol(), rhs);
    }

    void postTransformSend(core::Context ctx, ast::ExpressionPtr &tree) {
        auto &send = ast::cast_tree_nonnull<ast::Send>(tree);
        if (send.recv.isSelfReference()) {
            if (send.fun == core::Names::mixesInClassMethods()) {
                this->todoClassMethods_.emplace_back(ctx.file, ctx.owner, &send);
            } else if (send.fun == core::Names::requiresAncestor()) {
                if (ctx.state.cacheSensitiveOptions.requiresAncestorEnabled) {
                    this->todoRequiredAncestors_.emplace_back(ctx.file, ctx.owner.asClassOrModuleRef(), &send);
                }
            }
        } else {
            auto recvAsConstantLit = ast::cast_tree<ast::ConstantLit>(send.recv);
            if (recvAsConstantLit != nullptr && recvAsConstantLit->symbol() == core::Symbols::Magic()) {
                if (send.fun == core::Names::mixesInClassMethods()) {
                    this->todoClassMethods_.emplace_back(ctx.file, ctx.owner, &send);
                } else if (send.fun == core::Names::requiresAncestor()) {
                    if (ctx.state.cacheSensitiveOptions.requiresAncestorEnabled) {
                        this->todoRequiredAncestors_.emplace_back(ctx.file, ctx.owner.asClassOrModuleRef(), &send);
                    }
                }
            }
        }
    }

    static bool compareFiles(const core::GlobalState &gs, core::FileRef lhs, core::FileRef rhs) {
        core::StrictLevel left = core::StrictLevel::Strong;
        core::StrictLevel right = core::StrictLevel::Strong;

        if (lhs.exists()) {
            left = lhs.data(gs).strictLevel;
        }
        if (rhs.exists()) {
            right = rhs.data(gs).strictLevel;
        }
        if (left != right) {
            return right < left;
        }
        return lhs < rhs;
    }

    static bool compareLocOffsets(core::LocOffsets lhs, core::LocOffsets rhs) {
        if (lhs.beginPos() != rhs.beginPos()) {
            return lhs.beginPos() < rhs.beginPos();
        }
        return lhs.endPos() < rhs.endPos();
    }

    static int constantDepth(ast::ConstantLit *exp) {
        struct Walker {
            int depth = 0;
            bool hasOriginalPath = false;

            bool onRoot(core::LocOffsets, core::SymbolRef, bool isConstant) {
                if (hasOriginalPath && isConstant) {
                    depth++;
                }
                return true;
            }

            bool onPart(core::LocOffsets, core::SymbolRef, core::NameRef, bool isOutermost) {
                hasOriginalPath = true;
                if (!isOutermost) {
                    depth++;
                }
                return true;
            }
        } walker;
        exp->walkOriginalPath(walker);
        return walker.depth;
    }

    static core::ClassOrModuleRef resolvePayloadSuperclassClassName(const core::GlobalState &gs,
                                                                    string_view className) {
        if (className.empty()) {
            return core::Symbols::noClassOrModule();
        }

        auto current = core::Symbols::root();
        for (string_view part : absl::StrSplit(className, "::")) {
            auto partName = gs.lookupNameConstant(part);
            if (!partName.exists()) {
                return core::Symbols::noClassOrModule();
            }

            auto next = current.data(gs)->findMember(gs, partName);
            if (!next.exists() || !next.isClassOrModule()) {
                return core::Symbols::noClassOrModule();
            }
            current = next.asClassOrModuleRef();
        }

        return current;
    }

    struct ResolveWalkResult {
        vector<ResolveItems<ConstantResolutionItem>> todo_;
        vector<ResolveItems<AncestorResolutionItem>> todoAncestors_;
        vector<ResolveItems<ClassAliasResolutionItem>> todoClassAliases_;
        vector<ResolveItems<TypeAliasResolutionItem>> todoTypeAliases_;
        vector<ResolveItems<ClassMethodsResolutionItem>> todoClassMethods_;
        vector<ResolveItems<RequireAncestorResolutionItem>> todoRequiredAncestors_;
        vector<ResolveItems<PackageReference>> packageReferences_;
        vector<ast::ParsedFile> trees;

        // Consume the todos, and reset the internal state of the `ResolveConstantsWalk`.
        void consume(core::FileRef file, ResolveConstantsWalk &constants) {
            // Reset the internal state of the walk
            constants.nesting_ = nullptr;
            constants.loadScopeDepth_ = 0;

            // We leave `constants.firstDefinitionLocs` alone here as it acts as a cache across trees.

            if (!constants.todo_.empty()) {
                this->todo_.emplace_back(file, move(constants.todo_));
            }
            if (!constants.todoAncestors_.empty()) {
                this->todoAncestors_.emplace_back(file, move(constants.todoAncestors_));
            }
            if (!constants.todoClassAliases_.empty()) {
                this->todoClassAliases_.emplace_back(file, move(constants.todoClassAliases_));
            }
            if (!constants.todoTypeAliases_.empty()) {
                this->todoTypeAliases_.emplace_back(file, move(constants.todoTypeAliases_));
            }
            if (!constants.todoClassMethods_.empty()) {
                this->todoClassMethods_.emplace_back(file, move(constants.todoClassMethods_));
            }
            if (!constants.todoRequiredAncestors_.empty()) {
                this->todoRequiredAncestors_.emplace_back(file, move(constants.todoRequiredAncestors_));
            }
            if (!constants.packageReferences_.empty()) {
                this->packageReferences_.emplace_back(file, move(constants.packageReferences_));
            }
        }
    };

    static ast::ParsedFilesOrCancelled resolveConstants(core::GlobalState &gs, vector<ast::ParsedFile> trees,
                                                        WorkerPool &workers) {
        for (const auto &tree : trees) {
            auto package = gs.packageDB().getPackageNameForFile(tree.file);
            if (package.exists()) {
                gs.packageDB().getPackageInfoNonConst(package)->resetPackageReferences(tree.file);
            }
        }

        UnorderedSet<core::ClassOrModuleRef> suppressPayloadSuperclassRedefinitionFor;
        for (string_view className : gs.suppressPayloadSuperclassRedefinitionFor) {
            auto klass = resolvePayloadSuperclassClassName(gs, className);
            if (!klass.exists()) {
                if (auto e = gs.beginError(core::Loc::none(), core::errors::Resolver::StubConstant)) {
                    e.setHeader("Unable to resolve constant `{}` provided via `{}`", className,
                                "--suppress-payload-superclass-redefinition-for");
                    e.addErrorNote("Double check that the provided class name exists, or delete this option\n"
                                   "    (which will be either from the command line args or from the `{}` file).",
                                   "sorbet/config");
                }
                continue;
            }

            auto klassDefinedInPayload =
                absl::c_any_of(klass.data(gs)->locs(), [&](auto &loc) { return loc.file().data(gs).isPayload(); });
            if (!klassDefinedInPayload) {
                if (auto e = gs.beginError(core::Loc::none(), core::errors::Resolver::RedefinitionOfParents)) {
                    e.setHeader("`{}` provided via `{}` is not defined in Sorbet's payload", klass.show(gs),
                                "--suppress-payload-superclass-redefinition-for");
                    e.addErrorNote("This option only applies to classes defined in Sorbet's payload.\n"
                                   "    Delete this option (from the command line args or from the `{}` file).",
                                   "sorbet/config");
                }
                continue;
            }

            suppressPayloadSuperclassRedefinitionFor.emplace(klass);
        }

        Timer timeit(gs.tracer(), "resolver.resolve_constants");
        auto resultq = make_shared<BlockingBoundedQueue<ResolveWalkResult>>(trees.size());
        auto fileq = make_shared<ConcurrentBoundedQueue<ast::ParsedFile>>(trees.size());
        for (auto &tree : trees) {
            fileq->push(move(tree), 1);
        }

        workers.multiplexJob("resolveConstantsWalk", [&logger = gs.tracer(), &gs = as_const(gs), fileq, resultq]() {
            Timer timeit(logger, "ResolveConstantsWorker");
            ResolveConstantsWalk constants;
            ResolveWalkResult walkResult;
            vector<ast::ParsedFile> partiallyResolvedTrees;
            ast::ParsedFile job;
            auto computedTreesCount = 0ul;
            bool cancelled = false;
            for (auto result = fileq->try_pop(job); !result.done(); result = fileq->try_pop(job)) {
                if (result.gotItem()) {
                    computedTreesCount++;

                    if (!cancelled) {
                        if (computedTreesCount % 250 == 0 && gs.epochManager->wasTypecheckingCanceled()) {
                            cancelled = true;
                        }
                    } else {
                        continue;
                    }

                    core::Context ictx(gs, core::Symbols::root(), job.file);
                    ast::TreeWalk::apply(ictx, constants, job.tree);
                    partiallyResolvedTrees.emplace_back(move(job));
                    walkResult.consume(job.file, constants);
                }
            }
            if (!partiallyResolvedTrees.empty()) {
                walkResult.trees = move(partiallyResolvedTrees);
                resultq->push(move(walkResult), computedTreesCount);
            }
        });
        trees.clear();
        vector<ResolveItems<ConstantResolutionItem>> todo;
        vector<ResolveItems<AncestorResolutionItem>> todoAncestors;
        vector<ResolveItems<ClassAliasResolutionItem>> todoClassAliases;
        vector<ResolveItems<TypeAliasResolutionItem>> todoTypeAliases;
        vector<ResolveItems<ClassMethodsResolutionItem>> todoClassMethods;
        vector<ResolveItems<RequireAncestorResolutionItem>> todoRequiredAncestors;
        vector<ResolveItems<PackageReference>> packageReferences;

        {
            ResolveWalkResult threadResult;
            for (auto result = resultq->wait_pop_timed(threadResult, WorkerPool::BLOCK_INTERVAL(), gs.tracer());
                 !result.done();
                 result = resultq->wait_pop_timed(threadResult, WorkerPool::BLOCK_INTERVAL(), gs.tracer())) {
                if (result.gotItem()) {
                    todo.insert(todo.end(), make_move_iterator(threadResult.todo_.begin()),
                                make_move_iterator(threadResult.todo_.end()));
                    todoAncestors.insert(todoAncestors.end(), make_move_iterator(threadResult.todoAncestors_.begin()),
                                         make_move_iterator(threadResult.todoAncestors_.end()));
                    todoClassAliases.insert(todoClassAliases.end(),
                                            make_move_iterator(threadResult.todoClassAliases_.begin()),
                                            make_move_iterator(threadResult.todoClassAliases_.end()));
                    todoTypeAliases.insert(todoTypeAliases.end(),
                                           make_move_iterator(threadResult.todoTypeAliases_.begin()),
                                           make_move_iterator(threadResult.todoTypeAliases_.end()));
                    todoClassMethods.insert(todoClassMethods.end(),
                                            make_move_iterator(threadResult.todoClassMethods_.begin()),
                                            make_move_iterator(threadResult.todoClassMethods_.end()));
                    todoRequiredAncestors.insert(todoRequiredAncestors.end(),
                                                 make_move_iterator(threadResult.todoRequiredAncestors_.begin()),
                                                 make_move_iterator(threadResult.todoRequiredAncestors_.end()));
                    packageReferences.insert(packageReferences.end(),
                                             make_move_iterator(threadResult.packageReferences_.begin()),
                                             make_move_iterator(threadResult.packageReferences_.end()));
                    trees.insert(trees.end(), make_move_iterator(threadResult.trees.begin()),
                                 make_move_iterator(threadResult.trees.end()));
                }
            }
        }
        trackPackageReferences(gs, packageReferences);

        if (gs.epochManager->wasTypecheckingCanceled()) {
            return ast::ParsedFilesOrCancelled::cancel(std::move(trees), workers);
        }

        // Note: `todo` does not need to be sorted. There are no ordering effects on error production.

        fast_sort(todoAncestors, [](const auto &lhs, const auto &rhs) -> bool { return lhs.file < rhs.file; });
        fast_sort(todoClassAliases, [](const auto &lhs, const auto &rhs) -> bool { return lhs.file < rhs.file; });
        fast_sort(todoTypeAliases, [](const auto &lhs, const auto &rhs) -> bool { return lhs.file < rhs.file; });
        fast_sort(todoClassMethods, [](const auto &lhs, const auto &rhs) -> bool { return lhs.file < rhs.file; });
        fast_sort(todoRequiredAncestors, [](const auto &lhs, const auto &rhs) -> bool { return lhs.file < rhs.file; });

        ENFORCE(todoRequiredAncestors.empty() || gs.cacheSensitiveOptions.requiresAncestorEnabled);
        fast_sort(trees, [](const auto &lhs, const auto &rhs) -> bool { return lhs.file < rhs.file; });

        Timer timeit1(gs.tracer(), "resolver.resolve_constants.fixed_point");

        bool progress = true;
        bool first = true; // we need to run at least once to force class aliases and type aliases

        while (progress && (first || !todo.empty() || !todoAncestors.empty())) {
            first = false;
            counterInc("resolve.constants.retries");
            {
                Timer timeit(gs.tracer(), "resolver.resolve_constants.fixed_point.ancestors");
                // This is an optimization. The order should not matter semantically
                // We try to resolve most ancestors second because this makes us much more likely to resolve
                // everything else.
                long retries = 0;
                erase_if(todoAncestors,
                         [&gs, &retries, &suppressPayloadSuperclassRedefinitionFor](
                             ResolveItems<AncestorResolutionItem> &job) -> bool {
                             core::MutableContext ctx(gs, core::Symbols::root(), job.file);
                             const auto origSize = job.items.size();
                             erase_if(job.items, [&](AncestorResolutionItem &item) -> bool {
                                 auto resolved =
                                     resolveAncestorJob(ctx, item, suppressPayloadSuperclassRedefinitionFor, false);
                                 return resolved;
                             });
                             retries += origSize - job.items.size();
                             return job.items.empty();
                         });
                categoryCounterAdd("resolve.constants.ancestor", "retry", retries);
                progress = retries > 0;
            }
            {
                Timer timeit(gs.tracer(), "resolver.resolve_constants.fixed_point.constants");
                bool resolvedSomeConstants = resolveConstantResolutionItems(gs, todo, packageReferences, workers);
                trackPackageReferences(gs, packageReferences);
                progress = progress || resolvedSomeConstants;
            }
            {
                Timer timeit(gs.tracer(), "resolver.resolve_constants.fixed_point.class_aliases");
                // This is an optimization. The order should not matter semantically
                // This is done as a "pre-step" because the first iteration of this effectively ran in TreeWalk.
                // every item in todoClassAliases implicitly depends on an item in item in todo
                // there would be no point in running the todoClassAliases step before todo

                long retries = 0;
                erase_if(todoClassAliases, [&gs, &retries](ResolveItems<ClassAliasResolutionItem> &job) -> bool {
                    core::MutableContext ctx(gs, core::Symbols::root(), job.file);
                    auto origSize = job.items.size();
                    erase_if(job.items,
                             [&](ClassAliasResolutionItem &item) -> bool { return resolveClassAliasJob(ctx, item); });
                    retries += origSize - job.items.size();
                    return job.items.empty();
                });
                categoryCounterAdd("resolve.constants.aliases", "retry", retries);
                progress = progress || retries > 0;
            }
            {
                Timer timeit(gs.tracer(), "resolver.resolve_constants.fixed_point.type_aliases");
                long retries = 0;
                erase_if(todoTypeAliases, [&gs, &retries](ResolveItems<TypeAliasResolutionItem> &job) -> bool {
                    core::MutableContext ctx(gs, core::Symbols::root(), job.file);
                    auto origSize = job.items.size();
                    erase_if(job.items,
                             [&](TypeAliasResolutionItem &item) -> bool { return resolveTypeAliasJob(ctx, item); });
                    retries += origSize - job.items.size();
                    return job.items.empty();
                });
                categoryCounterAdd("resolve.constants.typealiases", "retry", retries);
                progress = progress || retries > 0;
            }
        }

        {
            Timer timeit(gs.tracer(), "resolver.mixes_in_class_methods");
            for (auto &job : todoClassMethods) {
                for (auto &todo : job.items) {
                    resolveClassMethodsJob(gs, todo);
                }
            }
        }

        {
            Timer timeit(gs.tracer(), "resolver.requires_ancestor");
            for (auto &job : todoRequiredAncestors) {
                for (auto &todo : job.items) {
                    resolveRequiredAncestorsJob(gs, todo);
                }
            }
        }

        // We can no longer resolve new constants. All the code below reports errors

        categoryCounterAdd("resolve.constants.nonancestor", "failure", todo.size());
        categoryCounterAdd("resolve.constants.ancestor", "failure", todoAncestors.size());

        /*
         * Sort errors so we choose a deterministic error to report for each
         * missing constant:
         *
         * - Visit the strictest files first. If we were to report an error in
         *     an untyped file it would get suppressed, even if the same error
         *     also appeared in a typed file.
         *
         * - Break ties within strictness levels by file ID. We populate file
         *     IDs in the order we are given files on the command-line, so this
         *     means users see the error on the first file they provided.
         *
         * - Within a file, report the first occurrence.
         */
        fast_sort(todo,
                  [&gs](const auto &lhs, const auto &rhs) -> bool { return compareFiles(gs, lhs.file, rhs.file); });

        for (auto &todos : todo) {
            fast_sort(todos.items, [](const ConstantResolutionItem &lhs, const ConstantResolutionItem &rhs) -> bool {
                if (lhs.out->loc() == rhs.out->loc()) {
                    return constantDepth(lhs.out) < constantDepth(rhs.out);
                }
                return compareLocOffsets(lhs.out->loc(), rhs.out->loc());
            });
        }

        fast_sort(todoAncestors,
                  [&gs](const auto &lhs, const auto &rhs) -> bool { return compareFiles(gs, lhs.file, rhs.file); });

        for (auto &todos : todoAncestors) {
            fast_sort(todos.items, [](const AncestorResolutionItem &lhs, const AncestorResolutionItem &rhs) -> bool {
                if (lhs.ancestor->loc() == rhs.ancestor->loc()) {
                    return constantDepth(lhs.ancestor) < constantDepth(rhs.ancestor);
                }
                return compareLocOffsets(lhs.ancestor->loc(), rhs.ancestor->loc());
            });
        }

        {
            Timer timeit(gs.tracer(), "resolver.resolve_constants.errors");

            // Only give suggestions for the first several constants, because fuzzy suggestions are expensive.
            int suggestionCount = 0;
            for (auto &job : todo) {
                for (auto &item : job.items) {
                    constantResolutionFailed(gs, job.file, item, suggestionCount);
                }
            }

            for (auto &job : todoClassAliases) {
                core::MutableContext ctx(gs, core::Symbols::root(), job.file);
                for (auto &item : job.items) {
                    resolveClassAliasJob(ctx, item);
                }
            }

            for (auto &job : todoAncestors) {
                core::MutableContext ctx(gs, core::Symbols::root(), job.file);
                for (auto &item : job.items) {
                    auto resolved = resolveAncestorJob(ctx, item, suppressPayloadSuperclassRedefinitionFor, true);
                    if (!resolved) {
                        resolved = resolveAncestorJob(ctx, item, suppressPayloadSuperclassRedefinitionFor, true);
                        ENFORCE(resolved);
                    }
                }
            }
        }

        for (auto &job : todoClassMethods) {
            for (auto &todo : job.items) {
                saveClassMethodsForHashing(gs, todo);
            }
        }
        todoClassMethods.clear();

        for (auto &job : todoRequiredAncestors) {
            for (auto &todo : job.items) {
                saveRequiredAncestorForHashing(gs, todo);
            }
        }
        todoRequiredAncestors.clear();

        if (gs.epochManager->wasTypecheckingCanceled()) {
            return ast::ParsedFilesOrCancelled::cancel(std::move(trees), workers);
        }

        return trees;
    }
};

class ResolveTypeMembersAndFieldsWalk {
    // A type_member, type_template, or T.type_alias that needs to have types
    // resolved.
    struct ResolveAssignItem {
        // The owner at the time the assignment was encountered.
        core::SymbolRef owner;

        // The symbol being populated, either a type alias or an individual
        // type_member.
        core::SymbolRef lhs;

        // The type_member, type_template, or type_alias of the RHS.
        ast::Send *rhs;

        // The symbols that this alias depends on that have type members.
        vector<core::SymbolRef> dependencies;

        core::FileRef file;
    };

    struct ResolveAttachedClassItem {
        core::SymbolRef owner;
        core::ClassOrModuleRef klass;
        core::FileRef file;
    };

    struct ResolveCastItem {
        core::FileRef file;
        core::SymbolRef owner;
        ast::Cast *cast;
        bool inFieldAssign;
    };

    struct ResolveFieldItem {
        core::FileRef file;
        core::SymbolRef owner;
        ast::UnresolvedIdent *ident;
        ast::Cast *cast;
        bool atTopLevel = false;
    };

    struct ResolveSimpleStaticFieldItem {
        core::FieldRef sym;
        core::TypePtr resultType;
    };

    struct ResolveStaticFieldItem {
        core::FileRef file;
        core::FieldRef sym;
        ast::Assign *asgn;
    };

    struct ResolveMethodAliasItem {
        core::FileRef file;
        core::ClassOrModuleRef owner;
        core::LocOffsets funLoc;
        core::LocOffsets fromNameLoc;
        core::LocOffsets toNameLoc;
        core::NameRef toName;
        core::NameRef fromName;
    };

    struct RecordSealedSubclassItem {
        core::ClassOrModuleRef sealedClass;
        core::ClassOrModuleRef subclass;
    };

    struct CheckTrackedDescendantItem {
        core::ClassOrModuleRef superClass;
        core::ClassOrModuleRef subclass;
    };

    struct ResolveTrackDescendantItem {
        core::FileRef file;
        const ast::Send *send;
    };

    struct ResolveTypeMembersAndFieldsWorkerResult {
        vector<ast::ParsedFile> files;
        vector<ResolveAssignItem> todoAssigns;
        vector<ResolveAttachedClassItem> todoAttachedClassItems;
        vector<core::SymbolRef> todoUntypedResultTypes;
        vector<ResolveCastItem> todoResolveCastItems;
        vector<ResolveFieldItem> todoResolveFieldItems;
        vector<ResolveStaticFieldItem> todoResolveStaticFieldItems;
        vector<ResolveSimpleStaticFieldItem> todoResolveSimpleStaticFieldItems;
        vector<ResolveMethodAliasItem> todoMethodAliasItems;
        vector<RecordSealedSubclassItem> todoSealedSubclassItems;
        vector<CheckTrackedDescendantItem> todoCheckTrackedDescendantItems;
        vector<ResolveTrackDescendantItem> todoResolveTrackDescendants;
    };

    struct ResolveTypeMembersAndFieldsResult {
        vector<ast::ParsedFile> trees;
        vector<ResolveCastItem> todoResolveCastItems;
    };

    vector<ResolveAssignItem> todoAssigns_;
    vector<ResolveAttachedClassItem> todoAttachedClassItems_;
    vector<core::SymbolRef> todoUntypedResultTypes_;
    vector<ResolveCastItem> todoResolveCastItems_;
    vector<ResolveFieldItem> todoResolveFieldItems_;
    vector<ResolveStaticFieldItem> todoResolveStaticFieldItems_;
    vector<ResolveSimpleStaticFieldItem> todoResolveSimpleStaticFieldItems_;
    vector<ResolveMethodAliasItem> todoMethodAliasItems_;
    vector<RecordSealedSubclassItem> todoSealedSubclassItems_;
    vector<CheckTrackedDescendantItem> todoCheckTrackedDescendantItems_;
    vector<ResolveTrackDescendantItem> todoResolveTrackDescendants_;

    // State for tracking type usage inside of a type alias or type member
    // definition
    bool trackDependencies_ = false;
    vector<bool> classOfDepth_;
    vector<core::SymbolRef> dependencies_;
    vector<int> nestedBlockCounts;
    vector<bool> inFieldAssign;

    void extendClassOfDepth(ast::Send &send) {
        if (trackDependencies_) {
            classOfDepth_.emplace_back(isT(send.recv) && send.fun == core::Names::classOf());
        }
    }

    static bool isTodo(const core::TypePtr &type) {
        return core::isa_type<core::ClassType>(type) &&
               core::cast_type_nonnull<core::ClassType>(type).symbol == core::Symbols::todo();
    }

    static bool isLHSResolved(core::Context ctx, core::SymbolRef sym) {
        if (sym.isTypeMember()) {
            auto lambdaParam = core::cast_type<core::LambdaParam>(sym.asTypeMemberRef().data(ctx)->resultType);
            ENFORCE(lambdaParam != nullptr);

            // both bounds are set to todo in the namer, so it's sufficient to
            // just check one here.
            return !isTodo(lambdaParam->lowerBound);
        }

        return !isTodo(sym.resultType(ctx));
    }

    static bool isGenericResolved(core::Context ctx, core::SymbolRef sym) {
        if (sym.isClassOrModule()) {
            return absl::c_all_of(sym.asClassOrModuleRef().data(ctx)->typeMembers(),
                                  [&](core::SymbolRef tm) { return isLHSResolved(ctx, tm); });
        }

        return isLHSResolved(ctx, sym);
    }

    // Resolve a cast to a simple, non-generic class type (e.g., T.let(x, ClassOrModule)). Returns `false` if
    // `ResolveCastItem` is not simple.
    [[nodiscard]] static bool tryResolveSimpleClassCastItem(const core::GlobalState &gs, ResolveCastItem &job) {
        if (!ast::isa_tree<ast::ConstantLit>(job.cast->typeExpr)) {
            return false;
        }

        auto &lit = ast::cast_tree_nonnull<ast::ConstantLit>(job.cast->typeExpr);
        if (!lit.symbol().isClassOrModule()) {
            return false;
        }

        auto data = lit.symbol().asClassOrModuleRef().data(gs);

        // A class with type members is not simple.
        if (!data->typeMembers().empty()) {
            return false;
        }

        bool lastTry = false;
        return resolveCastItem(gs, job, lastTry);
    }

    // Resolve a potentially more complex cast (e.g., may reference type member or alias).
    [[nodiscard]] static bool resolveCastItem(const core::GlobalState &gs, ResolveCastItem &job, bool lastTry) {
        ParsedSig emptySig;
        // Owner might be a class, because we haven't made the <static-init> methods yet.
        // Also, if we're in a field assign like `@x = ...`, don't use typeParameters, fields are
        // technically in class scope, not method scope.
        if (job.owner.isMethod() && !job.inFieldAssign) {
            for (const auto &typeParam : job.owner.asMethodRef().data(gs)->typeParameters()) {
                const auto &data = typeParam.data(gs);
                auto name = data->name.dataUnique(gs)->original; // unwrap UniqueNameKind::TypeVarName
                auto typeArgLoc = data->loc();
                // TypeParameter might be defined in an RBI file, and thus not be in the same file
                // as the `T.cast` is listed in.
                auto typeArgLocOffsets = typeArgLoc.file() == job.file ? typeArgLoc.offsets()
                                                                       : job.cast->typeExpr.loc().copyWithZeroLength();
                emptySig.typeParams.emplace_back(ParsedSig::TypeParamSpec{typeArgLocOffsets, name, data->resultType});
            }
        }
        auto allowSelfType = true;
        auto allowRebind = false;
        auto typeMember = TypeSyntaxArgs::TypeMember::Allowed;
        auto allowUnspecifiedTypeParameter = !lastTry;
        auto ctx = core::Context(gs, job.owner.enclosingClass(gs), job.file);
        auto type = TypeSyntax::getResultType(ctx, job.cast->typeExpr, emptySig,
                                              TypeSyntaxArgs{allowSelfType, allowRebind, typeMember,
                                                             allowUnspecifiedTypeParameter, core::Symbols::noSymbol()});
        if (type == core::Types::todo()) {
            return false;
        }

        job.cast->type = move(type);

        if (auto *kernelLambda = isKernelProcOrLambda(job.cast->arg)) {
            kernelLambda->fun = core::Names::lambdaTLet();
            kernelLambda->addPosArg(move(job.cast->typeExpr));
            job.cast->typeExpr = ast::MK::EmptyTree();
        }

        return true;
    }

    static core::TypePtr checkFieldTypeTodo(core::Context ctx, core::NameRef uidName, const ast::Cast *cast) {
        auto castType = cast->type;
        if (cast->type == core::Types::todo()) {
            if (auto e = ctx.beginError(cast->loc, core::errors::Resolver::InvalidDeclareVariables)) {
                e.setHeader("Unable to resolve declared type for `{}`", uidName.show(ctx));
                e.addErrorNote(
                    "One possible cause is attempting to declare the type of a field using `{}`.\n"
                    "    Type parameters are only valid within the scope of a method, while fields are in "
                    "class scope.\n"
                    "    Almost always, the fix is to make the enclosing class generic and use `{}` instead.",
                    "T.type_parameter", "type_member");
            }
            castType = core::Types::untypedUntracked();
        }

        return castType;
    }

    static void resolveField(core::MutableContext ctx, ResolveFieldItem &job) {
        auto cast = job.cast;

        core::ClassOrModuleRef scope;
        auto uid = job.ident;

        auto castType = checkFieldTypeTodo(ctx, uid->name, cast);
        core::TypePtr castTypeSeenFromScope;

        if (uid->kind == ast::UnresolvedIdent::Kind::Class) {
            if (!ctx.owner.isClassOrModule()) {
                if (auto e = ctx.beginError(uid->loc, core::errors::Resolver::InvalidDeclareVariables)) {
                    e.setHeader("The class variable `{}` must be declared at class scope", uid->name.show(ctx));
                }
            }

            scope = ctx.owner.enclosingClass(ctx);
        } else {
            scope = ctx.lookupSelfClass();
            // we need to check nested block counts because we want all fields to be declared on top level of either
            // class or body, rather then nested in some block
            if (job.atTopLevel && ctx.owner.isClassOrModule()) {
                // Declaring a class instance variable
            } else if ((ctx.owner.name(ctx) == core::Names::initialize() && job.atTopLevel) ||
                       // allow test_each(...) { before { @x = ... } }
                       (ctx.owner.name(ctx) == core::Names::beforeAngles())) {
                // Declaring a instance variable in either `initialize` or a `before do` block.
            } else if (ctx.owner.isMethod() &&
                       ctx.owner.asMethodRef().data(ctx)->owner.data(ctx)->isSingletonClass(ctx) &&
                       !core::Types::isSubType(ctx, core::Types::nilClass(), castType)) {
                // Declaring a class instance variable in a static method
                if (auto e = ctx.beginError(uid->loc, core::errors::Resolver::InvalidDeclareVariables)) {
                    e.setHeader("The singleton class instance variable `{}` must be declared inside the class body or "
                                "declared nilable",
                                uid->name.show(ctx));
                }
            } else {
                // c.f. the similarity between this resultTypeAsSeenFrom and the processBinding case for Cast
                castTypeSeenFromScope = core::Types::resultTypeAsSeenFromSelf(ctx, castType, scope);
                if (!core::Types::isSubType(ctx, core::Types::nilClass(), castTypeSeenFromScope)) {
                    // Inside a method; declaring a normal instance variable
                    if (auto e = ctx.beginError(uid->loc, core::errors::Resolver::InvalidDeclareVariables)) {
                        e.setHeader("The instance variable `{}` must be declared inside `{}` or declared nilable",
                                    uid->name.show(ctx), "initialize");
                    }
                }
            }
        }

        auto prior = scope.data(ctx)->findMember(ctx, uid->name);
        ENFORCE(prior.exists());
        ENFORCE(prior.isFieldOrStaticField());
        auto priorField = prior.asFieldRef();
        if (priorField.data(ctx)->resultType == core::Types::todo()) {
            // This was previously entered by namer and we are now resolving the type.
            priorField.data(ctx)->resultType = castType;
            return;
        }

        auto priorFieldResultType = priorField.data(ctx)->resultType;
        if (priorFieldResultType == nullptr || castType == nullptr) [[unlikely]] {
            const auto &file = ctx.file.data(ctx);
            fatalLogger->error(
                R"(msg="Bad core::Types::equiv in resolveField" path="{}" priorField="{}" resultTypeNull="{}" castTypeNull="{}")",
                file.path(), priorField.show(ctx), priorFieldResultType == nullptr ? "true" : "false",
                castType == nullptr ? "true" : "false");
            fatalLogger->error("source=\"{}\"", absl::CEscape(file.source()));
        }

        auto priorFieldResultTypeSeenFromScope =
            core::Types::resultTypeAsSeenFromSelf(ctx, priorFieldResultType, scope);
        if (castTypeSeenFromScope == nullptr) {
            // We might not have computed this yet, and to avoid eagerly computing it if we were
            // going to not need it due to an early exit, we make sure it's computed here.
            castTypeSeenFromScope = core::Types::resultTypeAsSeenFromSelf(ctx, castType, scope);
        }
        if (core::Types::equiv(ctx, priorFieldResultTypeSeenFromScope, castTypeSeenFromScope)) {
            // We already have a symbol for this field, and it matches what we already saw, so we can short circuit.
            return;
        }

        // We do some normalization here to ensure that the file / line we report the error on doesn't
        // depend on the order that we traverse files nor the order we traverse within a file.
        auto priorLoc = priorField.data(ctx)->loc();
        core::Loc reportOn;
        core::Loc errorLine;
        core::Loc thisLoc = core::Loc(job.file, uid->loc);
        if (thisLoc.file() == priorLoc.file()) {
            reportOn = thisLoc.beginPos() < priorLoc.beginPos() ? thisLoc : priorLoc;
            errorLine = thisLoc.beginPos() < priorLoc.beginPos() ? priorLoc : thisLoc;
        } else {
            reportOn = thisLoc.file() < priorLoc.file() ? thisLoc : priorLoc;
            errorLine = thisLoc.file() < priorLoc.file() ? priorLoc : thisLoc;
        }

        if (auto e = ctx.state.beginError(reportOn, core::errors::Resolver::DuplicateVariableDeclaration)) {
            e.setHeader("Redeclaring variable `{}` with mismatching type", uid->name.show(ctx));
            e.addErrorLine(errorLine, "Previous declaration is here:");
        }
    }

    // Resolve the type of the rhs of a constant declaration. This logic is
    // extremely simplistic; We only handle simple literals, and explicit casts.
    //
    // We don't handle array or hash literals, because intuiting the element
    // type (once we have generics) will be nontrivial.
    [[nodiscard]] static core::TypePtr resolveConstantType(core::Context ctx, const ast::ExpressionPtr &expr,
                                                           bool topCall, bool isFrozen) {
        core::TypePtr result;
        typecase(
            expr, [&](const ast::Literal &a) { result = core::Types::dropLiteral(ctx, a.value); },
            [&](const ast::ConstantLit &cnst) {
                if (topCall) {
                    // This needs to be treated as a static field class alias, which is handled elsewhere.
                    return;
                }

                ENFORCE(cnst.symbol().exists());
                if (!cnst.symbol().exists()) {
                    return;
                }

                if (cnst.symbol().isClassOrModule() && cnst.symbol() != core::Symbols::StubModule()) {
                    auto singletonClass = cnst.symbol().asClassOrModuleRef().data(ctx)->lookupSingletonClass(ctx);
                    if (singletonClass.data(ctx)->resultType == nullptr) {
                        // Has not been filled in yet, will be filled in during this phase.
                        return;
                    }
                    auto externalType = singletonClass.data(ctx)->externalType();
                    if (externalType.isUntyped()) {
                        return;
                    }
                    result = move(externalType);
                } else if (cnst.symbol().isStaticField(ctx)) {
                    auto sym = cnst.symbol().asFieldRef();
                    const auto &resultType = sym.data(ctx)->resultType;
                    if (core::isa_type<core::ClassType>(resultType)) {
                        auto classType = core::cast_type_nonnull<core::ClassType>(resultType);
                        if (!classType.symbol.data(ctx)->derivesFrom(ctx, core::Symbols::T_Enum())) {
                            return;
                        }
                        result = resultType;
                    }
                }
            },
            [&](const ast::Cast &cast) {
                if (cast.type == core::Types::todo()) {
                    return;
                }

                if (cast.cast != core::Names::let() && cast.cast != core::Names::uncheckedLet() &&
                    cast.cast != core::Names::assumeType()) {
                    if (auto e = ctx.beginError(cast.loc, core::errors::Resolver::ConstantAssertType)) {
                        e.setHeader("Use `{}` to specify the type of constants", "T.let");
                    }
                }
                // Don't recurse--just take the type from the cast verbatim (no inference)
                result = cast.type;
            },
            [&](const ast::Assign &asgn) {
                result = resolveConstantType(ctx, asgn.rhs, /* topCall */ false, /* isFrozen */ false);
            },
            [&](const ast::Array &arr) {
                if (arr.elems.empty()) {
                    // Require type annotation for empty array, instead of inferring something like
                    // T.untyped or T.noreturn
                    return;
                }

                vector<core::TypePtr> typeElems;
                typeElems.reserve(arr.elems.size());
                for (const auto &elem : arr.elems) {
                    auto typeElem = resolveConstantType(ctx, elem, /* topCall */ false, /* isFrozen */ false);
                    if (typeElem == nullptr) {
                        return;
                    }
                    typeElems.emplace_back(move(typeElem));
                }

                if (isFrozen) {
                    result = core::make_type<core::TupleType>(move(typeElems));
                } else {
                    result =
                        core::Types::arrayOf(ctx, core::Types::dropLiteral(ctx, core::Types::lubAll(ctx, typeElems)));
                }
            },
            [&](const ast::Send &send) {
                if (send.fun == core::Names::stringInterpolate()) {
                    result = core::Types::String();
                    return;
                }
                if (send.fun != core::Names::freeze() || send.hasNonBlockArgs() || send.hasBlock() ||
                    !(ast::isa_tree<ast::Array>(send.recv) || ast::isa_tree<ast::Hash>(send.recv))) {
                    return;
                }
                auto recvType = resolveConstantType(ctx, send.recv, /* topCall */ false, /* isFrozen */ true);
                if (recvType == nullptr) {
                    return;
                }
                result = move(recvType);
            },
            [&](const ast::InsSeq &outer) {
                result = resolveConstantType(ctx, outer.expr, /* topCall */ false, /* isFrozen */ false);
            },
            [&](const ast::ExpressionPtr &expr) {});
        return result;
    }

    // Tries to resolve the given static field. Returns Types::todo() if it is unable to resolve the field.
    [[nodiscard]] static core::TypePtr tryResolveStaticField(core::Context ctx, ResolveStaticFieldItem &job) {
        ENFORCE(job.sym.data(ctx)->flags.isStaticField);
        auto &asgn = job.asgn;
        auto data = job.sym.data(ctx);
        if (data->resultType == nullptr) {
            if (auto resultType = resolveConstantType(ctx, asgn->rhs, /* topCall */ false, /* isFrozen */ false)) {
                return resultType;
            }
        }
        // resultType was already set. We may be running on the incremental path. Force this field to be resolved in
        // `resolvedStaticField`, which may produce an error message.
        return core::Types::todo();
    }

    [[nodiscard]] static core::TypePtr resolveStaticField(core::Context ctx, ResolveStaticFieldItem &job) {
        ENFORCE(job.sym.data(ctx)->flags.isStaticField);
        auto &asgn = job.asgn;
        auto data = job.sym.data(ctx);
        // Hoisted out here to report an error from within resolveConstantType when using
        // `T.assert_type!` even on the fast path
        auto resultType = resolveConstantType(ctx, asgn->rhs, /* topCall */ true, /* isFrozen */ false);
        if (data->resultType == nullptr) {
            // Do not attempt to suggest types for aliases that fail to resolve in package files.
            if (resultType == nullptr && !ctx.file.data(ctx).isPackage(ctx)) {
                // Instead of emitting an error now, emit an error in infer that has a proper type suggestion
                auto rhs = move(job.asgn->rhs);
                auto loc = rhs.loc();
                if (!loc.exists()) {
                    // If the rhs happens to be an EmptyTree (e.g., `begin; end`) there will be no loc.
                    // In that case, use the assign's loc instead.
                    loc = job.asgn->loc;
                }
                job.asgn->rhs = ast::MK::Send1(loc, ast::MK::Magic(loc), core::Names::suggestConstantType(),
                                               loc.copyWithZeroLength(), move(rhs));
            }
        }
        // Always return the re-derived type, even on the fast path.
        return resultType;
    }

    static void resolveTypeMember(core::MutableContext ctx, core::TypeMemberRef lhs, ast::Send *rhs,
                                  vector<bool> &resolvedAttachedClasses) {
        auto data = lhs.data(ctx);
        auto owner = data->owner.asClassOrModuleRef();

        const core::LambdaParam *parentType = nullptr;
        auto parentMemberSymbol = owner.data(ctx)->superClass().data(ctx)->findMember(ctx, data->name);

        // check mixins if the type member doesn't exist in the parent
        if (!parentMemberSymbol.exists()) {
            for (auto mixin : owner.data(ctx)->mixins()) {
                parentMemberSymbol = mixin.data(ctx)->findMember(ctx, data->name);
                if (parentMemberSymbol.exists()) {
                    break;
                }
            }
        }

        core::TypeMemberRef parentMember = core::Symbols::noTypeMember();
        if (parentMemberSymbol.exists()) {
            if (parentMemberSymbol.isTypeMember()) {
                parentMember = parentMemberSymbol.asTypeMemberRef();
                parentType = core::cast_type<core::LambdaParam>(parentMember.data(ctx)->resultType);
                ENFORCE(parentType != nullptr);
            } else if (auto e = ctx.beginError(rhs->loc, core::errors::Resolver::ParentTypeBoundsMismatch)) {
                const auto parentShow = parentMemberSymbol.show(ctx);
                e.setHeader("`{}` is a type member but `{}` is not a type member", lhs.show(ctx), parentShow);
                e.addErrorLine(parentMemberSymbol.loc(ctx), "`{}` definition", parentShow);
            }
        }

        if (data->name == core::Names::Constants::AttachedClass() && owner.data(ctx)->isClass() &&
            owner != core::Symbols::Module() && !owner.data(ctx)->derivesFrom(ctx, core::Symbols::Module())) {
            // There isn't really a technical reason why we *can't* support this, but it's kind of
            // wierd, because it makes the `T.attached_class` type in a generic class stand for
            // something that has no connection whatsoever to the intrinsic notion of an attached class.
            if (auto e = ctx.beginError(rhs->loc, core::errors::Resolver::HasAttachedClassInClass)) {
                // This is the simple way to explain the error to users, even though the
                // condition above is more complicated. has_attached_class *is* allowed in a class
                // inherits from `::Module`, which includes `class ::Class` and `class ::Module`.
                // `::Class` cannot be subclassed directly, but `::Module` can (and it appears that
                // some gems do).
                //
                // But this phrasing is the easiest way to convey what's intended to a user.
                e.setHeader("`{}` can only be used inside a `{}`, not a `{}`",
                            core::Names::declareHasAttachedClass().show(ctx), "module", "class");
            }
        }

        // Initialize the resultType to a LambdaParam with default bounds
        auto lambdaParam = core::make_type<core::LambdaParam>(lhs, core::Types::bottom(), core::Types::top());
        data->resultType = lambdaParam;
        auto memberType = core::cast_type<core::LambdaParam>(lambdaParam);

        core::Loc lowerBoundTypeLoc;
        core::Loc upperBoundTypeLoc;
        if (rhs->block() != nullptr) {
            if (const auto hash = ast::cast_tree<ast::Hash>(rhs->block()->body)) {
                for (const auto [keyExpr, value] : hash->kviter()) {
                    const auto key = ast::cast_tree<ast::Literal>(keyExpr);
                    if (key == nullptr || !key->isSymbol()) {
                        // Namer reported an error already
                        continue;
                    }

                    ParsedSig emptySig;
                    auto allowSelfType = true;
                    auto allowRebind = false;
                    auto typeMember = TypeSyntaxArgs::TypeMember::BannedInTypeMember;
                    auto allowUnspecifiedTypeParameter = false;
                    core::TypePtr resTy = TypeSyntax::getResultType(
                        ctx, value, emptySig,
                        TypeSyntaxArgs{allowSelfType, allowRebind, typeMember, allowUnspecifiedTypeParameter, lhs});

                    switch (key->asSymbol().rawId()) {
                        case core::Names::fixed().rawId():
                            memberType->lowerBound = resTy;
                            memberType->upperBound = resTy;
                            lowerBoundTypeLoc = ctx.locAt(value.loc());
                            upperBoundTypeLoc = ctx.locAt(value.loc());
                            break;

                        case core::Names::lower().rawId():
                            memberType->lowerBound = resTy;
                            lowerBoundTypeLoc = ctx.locAt(value.loc());
                            break;

                        case core::Names::upper().rawId():
                            memberType->upperBound = resTy;
                            upperBoundTypeLoc = ctx.locAt(value.loc());
                            break;
                    }
                }
            }
        }

        // If the parent bounds exists, validate the new bounds against those of the parent.
        if (parentType != nullptr) {
            auto parentData = parentMember.data(ctx);
            core::ErrorSection::Collector errorDetailsCollector;
            if (!core::Types::isSubType(ctx, parentType->lowerBound, memberType->lowerBound, errorDetailsCollector)) {
                auto errLoc = lowerBoundTypeLoc.exists() ? lowerBoundTypeLoc : ctx.locAt(rhs->loc);
                if (auto e = ctx.state.beginError(errLoc, core::errors::Resolver::ParentTypeBoundsMismatch)) {
                    e.setHeader("The `{}` type bound `{}` must be {} the parent's `{}` type bound `{}` "
                                "for {} `{}`",
                                data->flags.isFixed ? "fixed" : "lower", memberType->lowerBound.show(ctx),
                                parentData->flags.isFixed ? "equivalent to" : "a supertype of",
                                parentData->flags.isFixed ? "fixed" : "lower", parentType->lowerBound.show(ctx),
                                rhs->fun.show(ctx), data->name.show(ctx));
                    e.addErrorLine(parentMember.data(ctx)->loc(), "`{}` defined in parent here",
                                   parentMember.show(ctx));
                    e.addErrorSections(move(errorDetailsCollector));
                    if (lowerBoundTypeLoc.exists()) {
                        auto replacementType = ctx.state.suggestUnsafe.has_value() ? core::Types::untypedUntracked()
                                                                                   : parentType->lowerBound;
                        e.replaceWith("Replace with `T.untyped`", lowerBoundTypeLoc, "{}", replacementType.show(ctx));
                    }
                }
            }
            core::ErrorSection::Collector errorDetailsCollector2;
            if (!core::Types::isSubType(ctx, memberType->upperBound, parentType->upperBound, errorDetailsCollector2)) {
                auto errLoc = upperBoundTypeLoc.exists() ? upperBoundTypeLoc : ctx.locAt(rhs->loc);
                if (auto e = ctx.state.beginError(errLoc, core::errors::Resolver::ParentTypeBoundsMismatch)) {
                    e.setHeader("The `{}` type bound `{}` must be {} the parent's `{}` type bound `{}` "
                                "for {} `{}`",
                                data->flags.isFixed ? "fixed" : "upper", memberType->upperBound.show(ctx),
                                parentData->flags.isFixed ? "equivalent to" : "a subtype of",
                                parentData->flags.isFixed ? "fixed" : "upper", parentType->upperBound.show(ctx),
                                rhs->fun.show(ctx), data->name.show(ctx));
                    e.addErrorLine(parentMember.data(ctx)->loc(), "`{}` defined in parent here",
                                   parentMember.show(ctx));
                    e.addErrorSections(move(errorDetailsCollector2));
                    if (upperBoundTypeLoc.exists()) {
                        auto replacementType = ctx.state.suggestUnsafe.has_value() ? core::Types::untypedUntracked()
                                                                                   : parentType->upperBound;
                        e.replaceWith("Replace with `T.untyped`", upperBoundTypeLoc, "{}", replacementType.show(ctx));
                    }
                }
            }
        }

        // Ensure that the new lower bound is a subtype of the upper bound.
        // This will be a no-op in the case that the type member is fixed.
        core::ErrorSection::Collector errorDetailsCollector;
        if (!core::Types::isSubType(ctx, memberType->lowerBound, memberType->upperBound, errorDetailsCollector)) {
            if (auto e = ctx.beginError(rhs->loc, core::errors::Resolver::InvalidTypeMemberBounds)) {
                e.setHeader("The `{}` type bound `{}` is not a subtype of the `{}` type bound `{}` for `{}`", "lower",
                            memberType->lowerBound.show(ctx), "upper", memberType->upperBound.show(ctx), lhs.show(ctx));
                e.addErrorSections(move(errorDetailsCollector));
            }
        }

        // Once the owner has had all of its type members resolved, resolve the
        // AttachedClass on its singleton.
        if (isGenericResolved(ctx, owner)) {
            resolveAttachedClass(ctx, owner, resolvedAttachedClasses);
        }
    }

    static void resolveAttachedClass(core::MutableContext ctx, core::ClassOrModuleRef sym,
                                     vector<bool> &resolvedAttachedClasses) {
        // Avoid trying to re-resolve symbols that are already resolved.
        // This avoids (relatively) expensive findMember operations.
        if (resolvedAttachedClasses[sym.id()] == true) {
            return;
        }

        resolvedAttachedClasses[sym.id()] = true;

        auto singleton = sym.data(ctx)->lookupSingletonClass(ctx);
        if (!singleton.exists()) {
            return;
        }

        // NOTE: AttachedClass will not exist on `T.untyped`, which is a problem
        // because RuntimeProfiled is used as a synonym for `T.untyped`
        // internally.
        auto attachedClass = singleton.data(ctx)->findMember(ctx, core::Names::Constants::AttachedClass());
        if (!attachedClass.exists()) {
            return;
        }
        auto attachedClassTypeMember = attachedClass.asTypeMemberRef();
        auto lambdaParam = core::cast_type<core::LambdaParam>(attachedClassTypeMember.data(ctx)->resultType);
        ENFORCE(lambdaParam != nullptr);

        if (isTodo(lambdaParam->lowerBound)) {
            lambdaParam->upperBound = sym.data(ctx)->unsafeComputeExternalType(ctx);
            lambdaParam->lowerBound = core::Types::bottom();
        }

        // If all of the singleton members have been resolved, attempt to
        // resolve the singleton of the singleton, if it exists. This case is
        // not redundant with resolveTypeMember, as it will cover the case where
        // there are no non-AttachedClass type members defined on the singleton.
        if (isGenericResolved(ctx, singleton)) {
            // Since we've resolved the singleton's AttachedClass type member, check
            // to see if there's another singleton above that must also be resolved.
            auto parent = singleton.data(ctx)->lookupSingletonClass(ctx);
            if (parent.exists()) {
                resolveAttachedClass(ctx, singleton, resolvedAttachedClasses);
            }
        }
    }

    static void resolveTypeAlias(core::MutableContext ctx, core::SymbolRef lhs, ast::Send *rhs) {
        // this is provided by ResolveConstantsWalk
        ENFORCE(rhs->block() != nullptr);
        auto block = rhs->block();
        ENFORCE(block->body);

        auto allowSelfType = true;
        auto allowRebind = false;
        auto typeMember = TypeSyntaxArgs::TypeMember::BannedInTypeAlias;
        auto allowUnspecifiedTypeParameter = false;
        lhs.setResultType(ctx, TypeSyntax::getResultType(ctx, block->body, ParsedSig{},
                                                         TypeSyntaxArgs{allowSelfType, allowRebind, typeMember,
                                                                        allowUnspecifiedTypeParameter, lhs}));
    }

    static bool resolveAssign(core::MutableContext ctx, ResolveAssignItem &job, vector<bool> &resolvedAttachedClasses) {
        ENFORCE(job.lhs.isTypeAlias(ctx) || job.lhs.isTypeMember());

        erase_if(job.dependencies, [&](core::SymbolRef dep) {
            if (isGenericResolved(ctx, dep)) {
                if (dep.isClassOrModule()) {
                    // `dep`'s dependencies are resolved. Compute its externalType here so that we can resolve this
                    // type member or type alias's type.
                    dep.asClassOrModuleRef().data(ctx)->unsafeComputeExternalType(ctx);
                }
                return true;
            }
            return false;
        });
        if (!job.dependencies.empty()) {
            return false;
        }
        if (job.lhs.isTypeMember()) {
            resolveTypeMember(ctx.withOwner(job.owner), job.lhs.asTypeMemberRef(), job.rhs, resolvedAttachedClasses);
        } else if (!isLHSResolved(ctx, job.lhs)) {
            resolveTypeAlias(ctx.withOwner(job.owner), job.lhs, job.rhs);
        }

        return true;
    }

    static void resolveMethodAlias(core::MutableContext ctx, const ResolveMethodAliasItem &job) {
        core::MethodRef toMethod = ctx.owner.asClassOrModuleRef().data(ctx)->findMethodNoDealias(job.toName);
        if (toMethod.exists()) {
            toMethod = toMethod.data(ctx)->dealiasMethod(ctx);
        }

        if (!toMethod.exists()) {
            if (auto e = ctx.beginError(job.toNameLoc, core::errors::Resolver::BadAliasMethod)) {
                e.setHeader("Can't make method alias from `{}` to non existing method `{}`", job.fromName.show(ctx),
                            job.toName.show(ctx));
                auto funLoc = ctx.locAt(job.funLoc);
                if (ctx.state.suggestUnsafe && funLoc.exists() && funLoc.source(ctx) == "alias_method") {
                    e.replaceWith("Insert `T.unsafe(self).`", funLoc.copyWithZeroLength(), "T.unsafe(self).");
                }
            }
            toMethod = core::Symbols::Sorbet_Private_Static_badAliasMethodStub();
        }

        core::MethodRef fromMethod = ctx.owner.asClassOrModuleRef().data(ctx)->findMethodNoDealias(job.fromName);
        if (fromMethod.exists() && fromMethod.data(ctx)->dealiasMethod(ctx) != toMethod) {
            if (auto e = ctx.beginError(job.fromNameLoc, core::errors::Resolver::BadAliasMethod)) {
                auto dealiased = fromMethod.data(ctx)->dealiasMethod(ctx);
                if (fromMethod == dealiased) {
                    e.setHeader("Redefining the existing method `{}` as a method alias", fromMethod.show(ctx));
                    e.addErrorLine(fromMethod.data(ctx)->loc(), "Previous definition");
                } else {
                    e.setHeader("Redefining method alias `{}` from `{}` to `{}`", fromMethod.show(ctx),
                                dealiased.show(ctx), toMethod.show(ctx));
                    e.addErrorLine(fromMethod.data(ctx)->loc(), "Previous alias definition");
                    e.addErrorLine(dealiased.data(ctx)->loc(), "Previous alias pointed to");
                    e.addErrorLine(toMethod.data(ctx)->loc(), "Redefining alias to");

                    // Add a fake keyword argument to remember the toName (for fast path hashing).
                    // It has to be a keyword arg, because names of positional args are ignored in hashing.
                    auto &arg = ctx.state.enterMethodParameter(ctx.locAt(job.toNameLoc), fromMethod, job.toName);
                    arg.flags.isKeyword = true;
                }
            }
            return;
        }

        // No need to make an alias when they're already the same symbol.
        if (fromMethod == toMethod) {
            return;
        }

        auto loc = ctx.locAt(job.fromNameLoc);
        auto alias = ctx.state.enterMethodSymbol(loc, job.owner, job.fromName);
        alias.data(ctx)->addLoc(ctx, loc);
        alias.data(ctx)->resultType = core::make_type<core::AliasType>(core::SymbolRef(toMethod));

        // Add a fake keyword argument to remember the toName (for fast path hashing).
        // It has to be a keyword arg, because names of positional args are ignored in hashing.
        auto &arg = ctx.state.enterMethodParameter(ctx.locAt(job.toNameLoc), alias, job.toName);
        arg.flags.isKeyword = true;
    }

    // The path that the `file` argument of `T::Descendants.register` must match: the path that Sorbet shows in error
    // messages.
    static string_view trackedDescendantPath(const core::GlobalState &gs, string_view path) {
        return gs.getPrintablePath(path);
    }

    // Maps a tracked superclass and a package to the `T::Descendants.register` call that registers the superclass's
    // descendants in that package.
    using TrackedDescendantRegistrations =
        UnorderedMap<pair<core::ClassOrModuleRef, core::packages::MangledName>, core::Loc>;

    // Returns the class or module that an argument to `T::Descendants.register` statically resolves to, if any.
    static core::ClassOrModuleRef registeredClassOrModule(const core::GlobalState &gs, const ast::ExpressionPtr &arg) {
        const auto cnst = ast::cast_tree<ast::ConstantLit>(arg);
        if (cnst == nullptr) {
            return core::ClassOrModuleRef();
        }
        auto sym = cnst->symbol();
        if (sym.exists()) {
            sym = sym.dealias(gs);
        }
        if (!sym.exists() || !sym.isClassOrModule() || sym == core::Symbols::StubModule()) {
            return core::ClassOrModuleRef();
        }
        return sym.asClassOrModuleRef();
    }

    // `isFastPath` is whether this is an incremental (LSP fast path) resolve, where a symbol's canonical loc may be
    // temporarily inaccurate.
    static void resolveTrackDescendant(core::GlobalState &gs, const ResolveTrackDescendantItem &todo,
                                       TrackedDescendantRegistrations &registrations, bool isFastPath) {
        const auto *send = todo.send;
        const auto loc = core::Loc(todo.file, send->loc);
        const auto packagesEnabled = gs.packageDB().enabled();
        if (!todo.file.data(gs).hasDescendantsRegistryPath(gs, packagesEnabled)) {
            if (auto e = gs.beginError(loc, core::errors::Resolver::InvalidDescendantRegistration)) {
                const auto &registryFilename = gs.descendantsRegistryFilename;
                if (registryFilename.empty()) {
                    e.setHeader("`{}` can only be called in an RBI file", send->fun.show(gs));
                } else if (packagesEnabled) {
                    e.setHeader("`{}` can only be called in a file named `{}`", send->fun.show(gs), registryFilename);
                } else {
                    e.setHeader("`{}` can only be called in `{}`", send->fun.show(gs), registryFilename);
                }
            }
            return;
        }

        const auto &superclassArg = send->getPosArg(0);
        const auto superclassSym = registeredClassOrModule(gs, superclassArg);
        if (!superclassSym.exists()) {
            const auto superclassLoc = core::Loc(todo.file, superclassArg.loc());
            if (auto e = gs.beginError(superclassLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
                e.setHeader("First argument to `{}` must be statically resolvable to a class or module",
                            send->fun.show(gs));
            }
            return;
        }

        const auto &subclassesArg = send->getPosArg(1);
        const auto subclasses = ast::cast_tree<ast::Hash>(subclassesArg);
        if (subclasses == nullptr) {
            const auto subclassesLoc = core::Loc(todo.file, subclassesArg.loc());
            if (auto e = gs.beginError(subclassesLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
                e.setHeader("Expected a hash literal mapping subclasses to file paths as the second argument to `{}`",
                            send->fun.show(gs));
            }
            return;
        }

        // Without packages, every file is in the same (nonexistent) package, so the descendants of each superclass
        // must all be registered in one call.
        const auto curPkgName = gs.packageDB().getPackageNameForFile(todo.file);
        const auto [prev, inserted] = registrations.try_emplace(make_pair(superclassSym, curPkgName), loc);
        if (!inserted) {
            // Still register the subclasses in this call, so that they don't also report errors.
            if (auto e = gs.beginError(loc, core::errors::Resolver::InvalidDescendantRegistration)) {
                e.setHeader("Descendants of `{}` have already been registered{}", superclassSym.show(gs),
                            packagesEnabled ? " in this package" : "");
                e.addErrorLine(prev->second, "Previously registered here");
            }
        }

        // Subclasses successfully registered by this call, mapped to the key that registered them.
        UnorderedMap<core::ClassOrModuleRef, core::Loc> registeredSubclasses;
        for (const auto [subclassArg, fileArg] : subclasses->kviter()) {
            const auto subclassLoc = core::Loc(todo.file, subclassArg.loc());
            const auto subclassSym = registeredClassOrModule(gs, subclassArg);
            if (!subclassSym.exists()) {
                if (auto e = gs.beginError(subclassLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
                    e.setHeader("Subclasses passed to `{}` must be statically resolvable to classes or modules",
                                send->fun.show(gs));
                }
                continue;
            }

            const auto fileLoc = core::Loc(todo.file, fileArg.loc());
            const auto fileStrLit = ast::cast_tree<ast::Literal>(fileArg);
            if (fileStrLit == nullptr || !fileStrLit->isString()) {
                if (auto e = gs.beginError(fileLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
                    e.setHeader("Expected a string file path for `{}`", subclassSym.show(gs));
                }
                continue;
            }

            const auto subclassDefLoc = subclassSym.data(gs)->loc();
            const auto subclassDefLocFile = subclassDefLoc.file();

            // Without packages, every file is in the same (nonexistent) package, so this never fails in non-packaged
            // mode.
            if (gs.packageDB().getPackageNameForFile(subclassDefLocFile) != curPkgName) {
                if (auto e = gs.beginError(subclassLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
                    e.setHeader("`{}` must be tracked in its own package", subclassSym.show(gs));
                }
                continue;
            }

            const auto subclassData = subclassSym.data(gs);
            if (!subclassData->derivesFrom(gs, superclassSym)) {
                if (auto e = gs.beginError(subclassLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
                    e.setHeader("`{}` is not a descendant of `{}`", subclassSym.show(gs), superclassSym.show(gs));
                    e.addErrorLine(subclassDefLoc, "`{}` defined here", subclassSym.show(gs));
                }
                continue;
            }

            if (!subclassData->onlyDirectlyDerivesFrom(gs, superclassSym)) {
                if (auto e = gs.beginError(subclassLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
                    e.setHeader("`{}` must only be a direct descendant of `{}`", subclassSym.show(gs),
                                superclassSym.show(gs));
                    e.addErrorLine(subclassDefLoc, "`{}` defined here", subclassSym.show(gs));
                }
                continue;
            }

            const auto fileStr = trackedDescendantPath(gs, fileStrLit->asString().shortName(gs));
            const auto subclassPath = trackedDescendantPath(gs, subclassDefLocFile.data(gs).path());
            // On the fast path, `subclassDefLoc` may point at a different file that also defines the subclass, so
            // only check the file on the slow path (where it's accurate). The registration is still recorded.
            if (!isFastPath && fileStr != subclassPath) {
                if (auto e = gs.beginError(fileLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
                    e.setHeader("`{}` is defined in `{}`, not in `{}`", subclassSym.show(gs), subclassPath, fileStr);
                }
                continue;
            }

            const auto [prevSubclass, subclassInserted] = registeredSubclasses.try_emplace(subclassSym, subclassLoc);
            if (!subclassInserted) {
                if (auto e = gs.beginError(subclassLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
                    e.setHeader("`{}` is already registered in this call", subclassSym.show(gs));
                    e.addErrorLine(prevSubclass->second, "Previously registered here");
                }
                continue;
            }

            subclassSym.data(gs)->recordTrackedSuperclass(gs, superclassSym);
        }
    }

    ast::UnresolvedIdent *unwrapFieldAssign(ast::Assign &asgn) {
        auto uid = ast::cast_tree<ast::UnresolvedIdent>(asgn.lhs);
        if (uid == nullptr) {
            return nullptr;
        }

        if (uid->kind != ast::UnresolvedIdent::Kind::Instance && uid->kind != ast::UnresolvedIdent::Kind::Class) {
            return nullptr;
        }

        return uid;
    }

    // Returns `true` if `asgn` is a field declaration.
    bool handleFieldDeclaration(core::Context ctx, ast::Assign &asgn) {
        auto uid = unwrapFieldAssign(asgn);
        if (uid == nullptr) {
            return false;
        }

        auto *recur = &asgn.rhs;
        while (auto outer = ast::cast_tree<ast::InsSeq>(*recur)) {
            recur = &outer->expr;
        }

        auto cast = ast::cast_tree<ast::Cast>(*recur);
        if (cast == nullptr) {
            return false;
        }

        if (cast->cast != core::Names::let()) {
            if (auto e = ctx.beginError(cast->loc, core::errors::Resolver::ConstantAssertType)) {
                string desc = uid->kind == ast::UnresolvedIdent::Kind::Instance ? "instance" : "class";
                e.setHeader("Use `{}` to specify the type of {} variables", "T.let", desc);
                auto rhsLoc = ctx.locAt(asgn.rhs.loc());
                auto argSource = ctx.locAt(cast->arg.loc()).source(ctx).value();
                auto typeSource = ctx.locAt(cast->typeExpr.loc()).source(ctx).value();
                e.replaceWith("Replace with `T.let`", rhsLoc, "T.let({}, {})", argSource, typeSource);
                if (cast->cast == core::Names::cast()) {
                    e.addErrorNote("If you really want to use `{}`, assign to an intermediate variable first and then "
                                   "assign that variable to `{}`",
                                   "T.cast", asgn.lhs.toString(ctx));
                }
            }
        }

        ENFORCE_NO_TIMER(!nestedBlockCounts.empty());
        todoResolveFieldItems_.emplace_back(
            ResolveFieldItem{ctx.file, ctx.owner, uid, cast, nestedBlockCounts.back() == 0});

        return true;
    }

    static void computeExternalTypes(core::GlobalState &gs) {
        Timer timeit(gs.tracer(), "resolver.computeExternalType");
        // Ensure all symbols have `externalType` computed.
        for (auto ref : gs.newClassOrModules()) {
            ref.data(gs)->unsafeComputeExternalType(gs);
        }
    }

    core::ClassOrModuleRef methodOwner(core::Context ctx) {
        core::ClassOrModuleRef owner = ctx.owner.enclosingClass(ctx);
        if (owner == core::Symbols::root()) {
            // Root methods end up going on object
            owner = core::Symbols::Object();
        }
        return owner;
    }

public:
    ResolveTypeMembersAndFieldsWalk() {
        nestedBlockCounts.emplace_back(0);
        inFieldAssign.emplace_back(false);
    }

    void preTransformClassDef(core::Context ctx, ast::ExpressionPtr &tree) {
        nestedBlockCounts.emplace_back(0);

        auto &klass = ast::cast_tree_nonnull<ast::ClassDef>(tree);

        // If this is a class with no type members defined, resolve attached
        // class. Otherwise, it will be resolved once all type members have been
        // resolved as well.
        if (isGenericResolved(ctx, klass.symbol)) {
            todoAttachedClassItems_.emplace_back(ResolveAttachedClassItem{ctx.owner, klass.symbol, ctx.file});
        }

        for (const auto &ancestor : klass.ancestors) {
            auto ancestorCnst = ast::cast_tree<ast::ConstantLit>(ancestor);
            if (ancestorCnst == nullptr) {
                continue;
            }

            auto dealiased = ancestorCnst->symbol().dealias(ctx);
            if (!dealiased.isClassOrModule()) {
                continue;
            }

            auto ancestorSym = dealiased.asClassOrModuleRef();
            if (ancestorSym.data(ctx)->flags.isTrackedSuperclass &&
                // We should not virally track subclasses of T::Enums in the descendants registry
                !ancestorSym.data(ctx)->derivesFrom(ctx.state, core::Symbols::T_Enum())) {
                todoCheckTrackedDescendantItems_.emplace_back(CheckTrackedDescendantItem{ancestorSym, klass.symbol});
            }

            if (!ancestorSym.data(ctx)->flags.isSealed) {
                continue;
            }

            todoSealedSubclassItems_.emplace_back(RecordSealedSubclassItem{ancestorSym, klass.symbol});
        }
    }

    void postTransformClassDef(core::Context ctx, ast::ExpressionPtr &tree) {
        nestedBlockCounts.pop_back();
    }

    void preTransformMethodDef(core::Context ctx, ast::ExpressionPtr &tree) {
        nestedBlockCounts.emplace_back(0);
    }

    void postTransformMethodDef(core::Context ctx, ast::ExpressionPtr &tree) {
        nestedBlockCounts.pop_back();
    }

    void preTransformBlock(core::Context ctx, ast::ExpressionPtr &tree) {
        ENFORCE_NO_TIMER(!nestedBlockCounts.empty());
        nestedBlockCounts.back() += 1;
    }

    void postTransformBlock(core::Context ctx, ast::ExpressionPtr &tree) {
        ENFORCE_NO_TIMER(!nestedBlockCounts.empty());
        nestedBlockCounts.back() -= 1;
    }

    void preTransformSend(core::Context ctx, ast::ExpressionPtr &tree) {
        auto &send = ast::cast_tree_nonnull<ast::Send>(tree);
        switch (send.fun.rawId()) {
            case core::Names::typeAlias().rawId():
            case core::Names::typeMember().rawId():
            case core::Names::typeTemplate().rawId():
                break;

            default:
                extendClassOfDepth(send);
                return;
        }

        if (send.fun == core::Names::typeAlias()) {
            // don't track dependencies if this is some other method named `type_alias`
            if (!isT(send.recv)) {
                extendClassOfDepth(send);
                return;
            }
        }

        trackDependencies_ = true;
        classOfDepth_.clear();
        dependencies_.clear();
    }

    void postTransformConstantLit(core::Context ctx, ast::ExpressionPtr &tree) {
        auto &lit = ast::cast_tree_nonnull<ast::ConstantLit>(tree);

        if (trackDependencies_) {
            core::SymbolRef symbol = lit.symbol().dealias(ctx);
            if (symbol == core::Symbols::T()) {
                return;
            }

            if (symbol.isClassOrModule()) {
                auto klass = symbol.asClassOrModuleRef();
                // This is the same as the implementation of T::Generic.[] in calls.cc
                // NOTE: the type members of these symbols will only be depended on during payload construction, as
                // after that their bounds will have been fully resolved.
                klass = klass.maybeUnwrapBuiltinGenericForwarder();

                // crawl up uses of `T.class_of` to find the right singleton symbol.
                // This is for cases like `T.class_of(T.class_of(A))`.
                for (auto it = classOfDepth_.rbegin(); it != classOfDepth_.rend() && *it; ++it) {
                    // ignore this as a potential dependency if the singleton
                    // doesn't exist -- this is an indication that there are no type
                    // members on the singleton.
                    klass = klass.data(ctx)->lookupSingletonClass(ctx);
                    if (!klass.exists()) {
                        return;
                    }
                }

                if (!klass.data(ctx)->typeMembers().empty()) {
                    dependencies_.emplace_back(klass);
                }
            } else if (symbol.isTypeAlias(ctx)) {
                dependencies_.emplace_back(symbol);
            }
        }
    }

    void postTransformSelf(core::Context ctx, ast::ExpressionPtr &tree) {
        if (trackDependencies_ && nestedBlockCounts.back() > 0 &&
            !ctx.owner.enclosingClass(ctx).data(ctx)->typeMembers().empty()) {
            dependencies_.emplace_back(ctx.owner);
        }
    }

    void postTransformCast(core::Context ctx, ast::ExpressionPtr &tree) {
        auto cast = ast::cast_tree<ast::Cast>(tree);
        if (cast->cast == core::Names::assumeType()) {
            if (cast->typeExpr.isSelfReference()) {
                // Resolve the type for `X = new` here because class symbols aren't populated until naming.
                auto klass = ctx.owner.enclosingClass(ctx);
                cast->typeExpr = ast::MK::Constant(cast->typeExpr.loc(), klass);
            }

            // This cast was not written by the user. Before we attempt to parse it as a type, let's
            // make sure that it's even possible to be valid.
            auto cnst = ast::cast_tree<ast::ConstantLit>(cast->typeExpr);
            ENFORCE(cnst != nullptr, "Rewriter should always use const for typeExpr, which should now be resolved");

            // Dealias to mimic how type_syntax parsing will work for constant lit node (e.g., want
            // to allow class aliases).
            auto dealiased = cnst->symbol().dealias(ctx);

            // Don't want the dealias to apply to the type alias, because MyTypeAlias.new is a runtime error.
            if (cnst->symbol().isTypeAlias(ctx) || !dealiased.isClassOrModule() ||
                dealiased.asClassOrModuleRef().data(ctx)->flags.isModule ||
                dealiased.asClassOrModuleRef().data(ctx)->typeArity(ctx) > 0) {
                // The rewriter was over-eager in attempting to infer type `A` for `A.new` because
                // `A` was not a class (or was a generic class, and thus generated the wrong annotation).
                // Get rid of the cast, replace it with the original arg.
                tree = move(cast->arg);
                return;
            }
        }

        ResolveCastItem item;
        item.file = ctx.file;
        item.owner = ctx.owner;
        item.cast = cast;
        item.inFieldAssign = this->inFieldAssign.back();
        if (!tryResolveSimpleClassCastItem(ctx.state, item)) {
            todoResolveCastItems_.emplace_back(move(item));
        }
    }

    void postTransformSend(core::Context ctx, ast::ExpressionPtr &tree) {
        auto &send = ast::cast_tree_nonnull<ast::Send>(tree);

        switch (send.fun.rawId()) {
            case core::Names::typeMember().rawId():
            case core::Names::typeTemplate().rawId():
            case core::Names::typeAlias().rawId():
                trackDependencies_ = false;
                break;

            default:
                if (trackDependencies_) {
                    classOfDepth_.pop_back();
                }
                break;
        }

        if (auto id = ast::cast_tree<ast::ConstantLit>(send.recv)) {
            if (id->symbol() != core::Symbols::T()) {
                if (id->symbol() == core::Symbols::T_Descendants()) {
                    if (send.fun == core::Names::register_()) {
                        if (send.numPosArgs() != 2 || send.hasKwArgs() || send.hasBlock()) {
                            if (auto e =
                                    ctx.beginError(send.loc, core::errors::Resolver::InvalidDescendantRegistration)) {
                                e.setHeader("`{}` must be called with exactly 2 positional arguments: a superclass and "
                                            "a hash literal mapping subclasses to file paths",
                                            send.fun.show(ctx));
                            }
                        } else {
                            todoResolveTrackDescendants_.emplace_back(ctx.file, &send);
                        }
                    }
                }

                return;
            }

            switch (send.fun.rawId()) {
                case core::Names::let().rawId():
                case core::Names::bind().rawId():
                case core::Names::uncheckedLet().rawId():
                case core::Names::assumeType().rawId():
                case core::Names::assertType().rawId():
                case core::Names::cast().rawId(): {
                    if (send.numPosArgs() < 2 || send.hasBlock()) {
                        return;
                    }

                    ENFORCE(false, "should have converted these to cast nodes");
                    return;
                }
                case core::Names::attachedClass().rawId(): {
                    if (send.numPosArgs() == 0 && !send.hasKwArgs()) {
                        send.recv = ast::MK::Magic(send.recv.loc());
                        send.addPosArg(ast::MK::Self(send.recv.loc()));
                    }
                    return;
                }
                case core::Names::revealType().rawId():
                case core::Names::absurd().rawId(): {
                    // These errors do not match up with our "upper error levels are super sets
                    // of errors from lower levels" claim. This is ONLY an error in lower levels.

                    string_view doWhat;
                    if (send.fun == core::Names::revealType()) {
                        doWhat = "reveal types";
                    } else if (send.fun == core::Names::absurd()) {
                        doWhat = "check exhaustiveness";
                    } else {
                        doWhat = "resolve strings to constants";
                    }

                    auto fun = fmt::format("T.{}", send.fun.show(ctx));
                    if (ctx.file.data(ctx).strictLevel <= core::StrictLevel::False) {
                        if (auto e = ctx.beginError(send.loc, core::errors::Resolver::RevealTypeInUntypedFile)) {
                            e.setHeader("`{}` can only {} in `{}` files (or higher)", fun, doWhat, "# typed: true");
                        }
                    }
                    return;
                }
                default:
                    return;
            }
        } else if (send.recv.isSelfReference()) {
            if (send.fun != core::Names::aliasMethod()) {
                return;
            }

            const auto numPosArgs = send.numPosArgs();
            if (numPosArgs != 2) {
                return;
            }

            InlinedVector<core::NameRef, 2> args;
            for (auto i = 0; i < numPosArgs; ++i) {
                auto &arg = send.getPosArg(i);
                auto lit = ast::cast_tree<ast::Literal>(arg);
                if (lit == nullptr || !lit->isSymbol()) {
                    continue;
                }
                core::NameRef name = lit->asSymbol();

                args.emplace_back(name);
            }
            if (args.size() != 2) {
                return;
            }

            auto fromName = args[0];
            auto toName = args[1];
            auto owner = methodOwner(ctx);

            todoMethodAliasItems_.emplace_back(ResolveMethodAliasItem{
                ctx.file,
                owner,
                send.funLoc,
                send.getPosArg(0).loc(),
                send.getPosArg(1).loc(),
                toName,
                fromName,
            });
        }
    }

    void preTransformAssign(core::Context ctx, ast::ExpressionPtr &tree) {
        auto &asgn = ast::cast_tree_nonnull<ast::Assign>(tree);
        auto uid = unwrapFieldAssign(asgn);
        auto foundField = uid != nullptr;
        this->inFieldAssign.emplace_back(foundField);
    }

    void postTransformAssign(core::Context ctx, ast::ExpressionPtr &tree) {
        this->inFieldAssign.pop_back();

        auto &asgn = ast::cast_tree_nonnull<ast::Assign>(tree);
        if (handleFieldDeclaration(ctx, asgn)) {
            return;
        }

        auto id = ast::cast_tree<ast::ConstantLit>(asgn.lhs);
        if (id == nullptr || !id->symbol().exists()) {
            return;
        }

        auto sym = id->symbol();
        auto send = ast::cast_tree<ast::Send>(asgn.rhs);
        if (send && (sym.isTypeAlias(ctx) || sym.isTypeMember())) {
            ENFORCE(!sym.isTypeMember() ||
                    (send->recv.isSelfReference() || ast::MK::isSorbetPrivateStatic(send->recv)));

            auto innerSend = send;
            if (innerSend->fun == core::Names::checked() && innerSend->numPosArgs() == 1 &&
                ast::isa_tree<ast::Literal>(innerSend->getPosArg(0))) {
                if (auto inner = ast::cast_tree<ast::Send>(innerSend->recv)) {
                    // We store the innerSend (if any) in the ResolveAssignItem because the
                    // type_alias case expects to be able to unwrap the `Block`.
                    innerSend = inner;
                }
            }

            if ((sym.isTypeAlias(ctx) && innerSend->fun != core::Names::typeAlias()) ||
                (sym.isTypeMember() && send->fun != core::Names::typeMember() &&
                 send->fun != core::Names::typeTemplate())) {
                // This is a reassignment of a constant that was declared as a type member or a type alias.
                // The redefinition error is reported elsewhere.
                return;
            }

            auto owner = sym.owner(ctx).asClassOrModuleRef();

            dependencies_.emplace_back(owner.data(ctx)->superClass());

            for (auto mixin : owner.data(ctx)->mixins()) {
                dependencies_.emplace_back(mixin);
            }

            todoAssigns_.emplace_back(ResolveAssignItem{ctx.owner, sym, innerSend, std::move(dependencies_), ctx.file});
        } else if (sym.isStaticField(ctx)) {
            ResolveStaticFieldItem job{ctx.file, sym.asFieldRef(), &asgn};
            auto resultType = tryResolveStaticField(ctx, job);
            if (resultType != core::Types::todo()) {
                todoResolveSimpleStaticFieldItems_.emplace_back(
                    ResolveSimpleStaticFieldItem{sym.asFieldRef(), resultType});
            } else {
                todoResolveStaticFieldItems_.emplace_back(move(job));
            }
        }

        if (send == nullptr) {
            return;
        }

        trackDependencies_ = false;
        dependencies_.clear();
        classOfDepth_.clear();
    }

    static ResolveTypeMembersAndFieldsResult
    run(core::GlobalState &gs, vector<ast::ParsedFile> trees, WorkerPool &workers,
        optional<absl::Span<const core::ClassOrModuleRef>> symbolsToRecompute) {
        Timer timeit(gs.tracer(), "resolver.type_params");

        auto inputq = make_shared<ConcurrentBoundedQueue<ast::ParsedFile>>(trees.size());
        auto outputq = make_shared<BlockingBoundedQueue<ResolveTypeMembersAndFieldsWorkerResult>>(trees.size());
        for (auto &tree : trees) {
            inputq->push(move(tree), 1);
        }
        trees.clear();

        workers.multiplexJob(
            "resolveTypeParamsWalk", [&logger = gs.tracer(), &gs = as_const(gs), inputq, outputq]() -> void {
                Timer timeit(logger, "resolveTypeParamsWalkWorker");
                ResolveTypeMembersAndFieldsWalk walk;
                ResolveTypeMembersAndFieldsWorkerResult output;
                ast::ParsedFile job;
                for (auto result = inputq->try_pop(job); !result.done(); result = inputq->try_pop(job)) {
                    if (result.gotItem()) {
                        core::Context ctx(gs, core::Symbols::root(), job.file);
                        ast::TreeWalk::apply(ctx, walk, job.tree);
                        output.files.emplace_back(move(job));
                    }
                }
                if (!output.files.empty()) {
                    output.todoAssigns = move(walk.todoAssigns_);
                    output.todoAttachedClassItems = move(walk.todoAttachedClassItems_);
                    output.todoUntypedResultTypes = move(walk.todoUntypedResultTypes_);
                    output.todoResolveCastItems = move(walk.todoResolveCastItems_);
                    output.todoResolveFieldItems = move(walk.todoResolveFieldItems_);
                    output.todoResolveStaticFieldItems = move(walk.todoResolveStaticFieldItems_);
                    output.todoResolveSimpleStaticFieldItems = move(walk.todoResolveSimpleStaticFieldItems_);
                    output.todoMethodAliasItems = move(walk.todoMethodAliasItems_);
                    output.todoSealedSubclassItems = move(walk.todoSealedSubclassItems_);
                    output.todoCheckTrackedDescendantItems = move(walk.todoCheckTrackedDescendantItems_);
                    output.todoResolveTrackDescendants = move(walk.todoResolveTrackDescendants_);
                    auto count = output.files.size();
                    outputq->push(move(output), count);
                }
            });

        vector<ast::ParsedFile> combinedFiles;
        // The following items are not flattened; it'd be expensive to do so on large projects (they contain every
        // field/method alias/etc for the entire workspace!)
        vector<vector<ResolveAssignItem>> combinedTodoAssigns;
        vector<vector<ResolveAttachedClassItem>> combinedTodoAttachedClassItems;
        vector<vector<core::SymbolRef>> combinedTodoUntypedResultTypes;
        vector<vector<ResolveCastItem>> combinedTodoResolveCastItems;
        vector<vector<ResolveFieldItem>> combinedTodoResolveFieldItems;
        vector<vector<ResolveStaticFieldItem>> combinedTodoResolveStaticFieldItems;
        vector<vector<ResolveSimpleStaticFieldItem>> combinedTodoResolveSimpleStaticFieldItems;
        vector<vector<ResolveMethodAliasItem>> combinedTodoMethodAliasItems;
        vector<vector<RecordSealedSubclassItem>> combinedTodoSealedSubclassItems;
        vector<vector<CheckTrackedDescendantItem>> combinedTodoCheckTrackDescendantItems;
        vector<vector<ResolveTrackDescendantItem>> combinedTodoResolveTrackDescendants;

        {
            ResolveTypeMembersAndFieldsWorkerResult threadResult;
            for (auto result = outputq->wait_pop_timed(threadResult, WorkerPool::BLOCK_INTERVAL(), gs.tracer());
                 !result.done();
                 result = outputq->wait_pop_timed(threadResult, WorkerPool::BLOCK_INTERVAL(), gs.tracer())) {
                if (result.gotItem()) {
                    combinedFiles.insert(combinedFiles.end(), make_move_iterator(threadResult.files.begin()),
                                         make_move_iterator(threadResult.files.end()));
                    combinedTodoAssigns.emplace_back(move(threadResult.todoAssigns));
                    combinedTodoAttachedClassItems.emplace_back(move(threadResult.todoAttachedClassItems));
                    combinedTodoUntypedResultTypes.emplace_back(move(threadResult.todoUntypedResultTypes));
                    combinedTodoResolveCastItems.emplace_back(move(threadResult.todoResolveCastItems));
                    combinedTodoResolveFieldItems.emplace_back(move(threadResult.todoResolveFieldItems));
                    combinedTodoResolveStaticFieldItems.emplace_back(move(threadResult.todoResolveStaticFieldItems));
                    combinedTodoResolveSimpleStaticFieldItems.emplace_back(
                        move(threadResult.todoResolveSimpleStaticFieldItems));
                    combinedTodoMethodAliasItems.emplace_back(move(threadResult.todoMethodAliasItems));
                    combinedTodoSealedSubclassItems.emplace_back(move(threadResult.todoSealedSubclassItems));
                    combinedTodoCheckTrackDescendantItems.emplace_back(
                        move(threadResult.todoCheckTrackedDescendantItems));
                    combinedTodoResolveTrackDescendants.emplace_back(move(threadResult.todoResolveTrackDescendants));
                }
            }
        }

        // Put files into a consistent order for subsequent passes.
        fast_sort(combinedFiles, [](auto &a, auto &b) -> bool { return a.file < b.file; });

        for (auto &threadTodo : combinedTodoUntypedResultTypes) {
            for (auto sym : threadTodo) {
                sym.setResultType(gs, core::Types::untypedUntracked());
            }
        }

        vector<bool> resolvedAttachedClasses(gs.classAndModulesUsed());
        for (auto &threadTodo : combinedTodoAttachedClassItems) {
            for (auto &job : threadTodo) {
                core::MutableContext ctx(gs, core::Symbols::root(), job.file);
                resolveAttachedClass(ctx, job.klass, resolvedAttachedClasses);
            }
        }

        // Resolve simple field declarations. Required so that `type_alias` can refer to an enum value type
        // (which is a static field). This is stronger than we need (we really only need the enum types)
        // but there's no particular reason to delay here.
        for (auto &threadTodo : combinedTodoResolveSimpleStaticFieldItems) {
            for (auto &job : threadTodo) {
                job.sym.data(gs)->resultType = job.resultType;
            }
        }

        // loop over any out-of-order type_member/type_alias references
        bool progress = true;
        while (progress && !combinedTodoAssigns.empty()) {
            progress = false;
            erase_if(combinedTodoAssigns, [&](vector<ResolveAssignItem> &threadTodos) {
                auto origSize = threadTodos.size();
                erase_if(threadTodos, [&](ResolveAssignItem &job) -> bool {
                    core::MutableContext ctx(gs, core::Symbols::root(), job.file);
                    return resolveAssign(ctx, job, resolvedAttachedClasses);
                });
                progress = progress || threadTodos.size() != origSize;
                return threadTodos.empty();
            });
        }

        // If there was a step with no progress, there's a cycle in the
        // type member/alias declarations. This is handled by reporting an error
        // at `typed: false`, and marking all of the involved type
        // members/aliases as T.untyped.
        if (!combinedTodoAssigns.empty()) {
            for (auto &threadTodos : combinedTodoAssigns) {
                for (auto &job : threadTodos) {
                    if (job.lhs.isTypeMember()) {
                        job.lhs.setResultType(gs, core::make_type<core::LambdaParam>(job.lhs.asTypeMemberRef(),
                                                                                     core::Types::untypedUntracked(),
                                                                                     core::Types::untypedUntracked()));
                    } else {
                        job.lhs.setResultType(gs, core::Types::untypedUntracked());
                    }

                    if (auto e = gs.beginError(job.lhs.loc(gs), core::errors::Resolver::TypeMemberCycle)) {
                        auto flavor = job.lhs.isTypeAlias(gs) ? "alias" : "member";
                        e.setHeader("Type {} `{}` is involved in a cycle", flavor, job.lhs.show(gs));
                    }
                }
            }
        }

        // Recompute selectively when possible, otherwise compute everything.
        if (symbolsToRecompute.has_value()) {
            Timer timeit(gs.tracer(), "resolver.computeExternalType");
            // Ensure all symbols have `externalType` computed.
            for (auto symbol : *symbolsToRecompute) {
                symbol.data(gs)->unsafeComputeExternalType(gs);
            }
        } else {
            computeExternalTypes(gs);
        }

        // Resolve the remaining casts and fields.
        vector<ResolveCastItem> stillPendingTodoResolveCastItems;
        for (auto &threadTodos : combinedTodoResolveCastItems) {
            for (auto &job : threadTodos) {
                auto lastTry = false;
                if (!resolveCastItem(gs, job, lastTry)) {
                    // Some cast items, like those using `T.type_parameter(:U)` have to resolve
                    // after resolveSigs.
                    // We're guaranteed that resolveSigs won't depend on these, because things like
                    // `T.type_parameter(:U)` are not valid in static fields and type aliases.
                    stillPendingTodoResolveCastItems.emplace_back(move(job));
                }
            }
        }
        for (auto &threadTodos : combinedTodoResolveFieldItems) {
            for (auto &job : threadTodos) {
                core::MutableContext ctx(gs, job.owner, job.file);
                resolveField(ctx, job);
            }
        }
        for (auto &threadTodos : combinedTodoResolveStaticFieldItems) {
            for (auto &job : threadTodos) {
                core::Context ctx(gs, job.sym, job.file);
                if (auto resultType = resolveStaticField(ctx, job)) {
                    job.sym.data(gs)->resultType = resultType;
                }
            }
        }
        for (auto &threadTodos : combinedTodoMethodAliasItems) {
            for (auto &job : threadTodos) {
                core::MutableContext ctx(gs, job.owner, job.file);
                resolveMethodAlias(ctx, job);
            }
        }
        {
            Timer timeit(gs.tracer(), "resolver.registerSealedSubclass");
            for (auto &threadTodos : combinedTodoSealedSubclassItems) {
                for (auto &[sealedClass, subclass] : threadTodos) {
                    sealedClass.data(gs)->recordSealedSubclass(gs, subclass);
                }
            }
        }
        {
            Timer timeit(gs.tracer(), "resolver.resolveTrackDescendants");
            // `symbolsToRecompute` is only set by `Resolver::runIncremental`.
            const auto isFastPath = symbolsToRecompute.has_value();
            TrackedDescendantRegistrations registrations;
            vector<ResolveTrackDescendantItem> todos;
            for (const auto &threadTodos : combinedTodoResolveTrackDescendants) {
                todos.insert(todos.end(), threadTodos.begin(), threadTodos.end());
            }
            // Process registrations in a deterministic order, so that duplicates are always reported on the same call.
            fast_sort(todos, [](const auto &left, const auto &right) {
                if (left.file != right.file) {
                    return left.file < right.file;
                }
                return left.send->loc.beginPos() < right.send->loc.beginPos();
            });
            for (const auto &todo : todos) {
                resolveTrackDescendant(gs, todo, registrations, isFastPath);
            }
        }
        {
            Timer timeit(gs.tracer(), "resolver.checkTrackedDescendants");
            for (const auto &threadTodos : combinedTodoCheckTrackDescendantItems) {
                for (const auto &[superclass, subclass] : threadTodos) {
                    // If the module `superclass` is also included through another mixin, `subclass` is registered
                    // against that mixin instead. Classes only ever reach here as the direct superclass.
                    if ((superclass.data(gs)->isModule() &&
                         subclass.data(gs)->transitivelyDerivesFromModule(gs, superclass)) ||
                        absl::c_contains(subclass.data(gs)->trackedSuperclasses(), superclass)) {
                        continue;
                    }

                    const auto subclassLoc = subclass.data(gs)->loc();
                    if (gs.packageDB().descendantsRegistryIgnoreTrackingInTests() &&
                        gs.packageDB().getPackageForSourceFile(gs, subclassLoc.file())->testPackage()) {
                        continue;
                    }

                    if (auto e = gs.beginError(subclassLoc, core::errors::Resolver::UntrackedDescendant)) {
                        e.setHeader("`{}` is a descendant of tracked class or module `{}` but isn't registered",
                                    subclass.show(gs), superclass.show(gs));
                        const auto &registryFilename = gs.descendantsRegistryFilename;
                        const auto registryFile =
                            registryFilename.empty() ? string("an RBI file") : fmt::format("`{}`", registryFilename);
                        e.addErrorNote("add `{} => \"{}\"` to T::Descendants.register({}, ...) in {}{}",
                                       subclass.show(gs), trackedDescendantPath(gs, subclassLoc.file().data(gs).path()),
                                       superclass.show(gs), registryFile,
                                       gs.packageDB().enabled() ? " in this package" : "");
                    }
                }
            }
        }

        return {move(combinedFiles), move(stillPendingTodoResolveCastItems)};
    }

    static void resolvePendingCastItems(const core::GlobalState &gs, vector<ResolveCastItem> &todoResolveCastItems) {
        for (auto &job : todoResolveCastItems) {
            auto lastTry = true;
            if (!resolveCastItem(gs, job, lastTry)) {
                auto errLoc = core::Loc(job.file, job.cast->loc);
                if (auto e = gs.beginError(errLoc, core::errors::Internal::InternalError)) {
                    e.setHeader("Invariant failed: cast items should always resolve on final try");
                    e.addErrorNote("Please report a bug to the Sorbet team");
                }
            }
        }
    }
};

class ResolveSignaturesWalk {
public:
    struct ResolveSignatureJob {
        core::ClassOrModuleRef owner;
        ast::MethodDef *mdef;
        core::LocOffsets loc;
        ParsedSig sig;
    };

    struct OverloadedMethodSignature {
        core::LocOffsets loc;
        ParsedSig sig;
        // N.B.: Unused if method has multiple signatures but is not overloaded.
        vector<bool> argsToKeep;
    };

    struct ResolveMultiSignatureJob {
        core::ClassOrModuleRef owner;
        ast::MethodDef *mdef;
        bool isOverloaded;
        InlinedVector<OverloadedMethodSignature, 2> sigs;
    };

    struct ResolveFileSignatures {
        core::FileRef file;
        vector<ResolveSignatureJob> sigs;
        vector<ResolveMultiSignatureJob> multiSigs;
    };

    struct ResolveSignaturesWalkResult {
        vector<ResolveFileSignatures> fileSigs;
        vector<ast::ParsedFile> trees;
    };

    vector<ResolveSignatureJob> signatureJobs;
    vector<ResolveMultiSignatureJob> multiSignatureJobs;

private:
    static ast::Local const *getArgLocal(core::Context ctx, const core::ParamInfo &argSym, const ast::MethodDef &mdef,
                                         int pos, bool isOverloaded) {
        if (!isOverloaded) {
            return ast::MK::arg2Local(mdef.params[pos]);
        }

        // we cannot rely on method and symbol arguments being aligned, as method could have more arguments.
        // we roundtrip through original symbol that is stored in mdef.
        auto internalNameToLookFor = argSym.name;
        auto originalParamIt = absl::c_find_if(mdef.symbol.data(ctx)->parameters,
                                               [&](const auto &param) { return param.name == internalNameToLookFor; });
        ENFORCE(originalParamIt != mdef.symbol.data(ctx)->parameters.end());
        auto realPos = originalParamIt - mdef.symbol.data(ctx)->parameters.begin();
        return ast::MK::arg2Local(mdef.params[realPos]);
    }

    static bool usesArgumentForwardingSyntax(core::Context ctx, core::MethodData methodInfo, const ast::MethodDef &mdef,
                                             bool isOverloaded) {
        // To match, the definition must have been desugared with at least 3 parameters named
        // `<fwd-args>`, `<fwd-kwargs>` and `<fwd-block>`
        auto len = methodInfo->parameters.size();
        if (len < 3) {
            return false;
        }

        auto l1 = getArgLocal(ctx, methodInfo->parameters[len - 3], mdef, len - 3, isOverloaded)->localVariable;
        if (l1._name != core::Names::fwdArgs()) {
            return false;
        }

        auto l2 = getArgLocal(ctx, methodInfo->parameters[len - 2], mdef, len - 2, isOverloaded)->localVariable;
        if (l2._name != core::Names::fwdKwargs()) {
            return false;
        }

        auto l3 = getArgLocal(ctx, methodInfo->parameters[len - 1], mdef, len - 1, isOverloaded)->localVariable;
        if (l3._name != core::Names::fwdBlock()) {
            return false;
        }

        return true;
    }

    struct OverloadedMethodArgInformation {
        vector<core::ParamInfo> posArgs;
        vector<core::ParamInfo> kwArgs;
        optional<core::ParamInfo> blkArg;
    };

    // This structure serves double duty: it holds information about a single sig and the
    // results of running it through fillInInfoFromSig and it also holds information about
    // merging the results of several such structures together from overloaded methods.
    struct OverloadedMethodSigInformation {
        bool hasKwArgs = false;
        // Optimistically assume this.
        bool allArgsMatched = true;
        bool hasMissingArgument = false;

        // This is used solely in the information for a single sig.
        optional<OverloadedMethodArgInformation> args;

        void merge(OverloadedMethodSigInformation &other) {
            this->hasKwArgs &= other.hasKwArgs;
            this->allArgsMatched &= other.allArgsMatched;
            this->hasMissingArgument |= other.hasMissingArgument;
        }
    };

    static OverloadedMethodSigInformation fillInInfoFromSig(core::MutableContext ctx, core::MethodRef method,
                                                            core::LocOffsets exprLoc, ParsedSig &sig, bool isOverloaded,
                                                            const ast::MethodDef &mdef) {
        ENFORCE(isOverloaded || mdef.symbol == method);
        ENFORCE(isOverloaded || method.data(ctx)->parameters.size() == mdef.params.size());

        if (!sig.seen.returns.exists() && !sig.seen.void_.exists()) {
            if (auto e = ctx.beginError(exprLoc, core::errors::Resolver::InvalidMethodSignature)) {
                e.setHeader("Malformed `{}`: No return type specified. Specify one with .returns()", "sig");
            }
        }
        if (sig.seen.returns.exists() && sig.seen.void_.exists()) {
            if (auto e = ctx.beginError(exprLoc, core::errors::Resolver::InvalidMethodSignature)) {
                e.setHeader("Malformed `{}`: Don't use both .returns() and .void", "sig");
            }
        }

        if (sig.seen.abstract.exists()) {
            method.data(ctx)->flags.isAbstract = true;
        }
        if (sig.seen.incompatibleOverride.exists() && sig.seen.incompatibleOverrideVisibility.exists()) {
            ENFORCE(sig.seen.override_.exists());
            if (auto e = ctx.beginError(sig.seen.override_, core::errors::Resolver::InvalidMethodSignature)) {
                e.setHeader("Malformed `{}`: Don't use both `{}` and `{}", "sig", "override(allow_incompatible: true)",
                            "override(allow_incompatible: :visibility)");
                auto deleteLoc = ctx.locAt(sig.seen.override_);
                auto dotAfterLoc = deleteLoc.copyEndWithZeroLength().adjust(ctx, 0, 1);
                if (dotAfterLoc.source(ctx) == ".") {
                    deleteLoc = deleteLoc.join(dotAfterLoc);
                }
                e.replaceWith("Remove this override", deleteLoc, "");
            }
            method.data(ctx)->flags.allowIncompatibleOverrideAll = true;
        } else if (sig.seen.incompatibleOverride.exists()) {
            method.data(ctx)->flags.allowIncompatibleOverrideAll = true;
        } else if (sig.seen.incompatibleOverrideVisibility.exists()) {
            method.data(ctx)->flags.allowIncompatibleOverrideVisibility = true;
        }
        if (!sig.typeParams.empty()) {
            method.data(ctx)->flags.isGenericMethod = true;
            for (auto &typeSpec : sig.typeParams) {
                if (typeSpec.type) {
                    auto name = ctx.state.freshNameUnique(core::UniqueNameKind::TypeVarName, typeSpec.name, 1);
                    auto sym =
                        ctx.state.enterTypeParameter(ctx.locAt(typeSpec.loc), method, name, core::Variance::CoVariant);
                    auto asTypeVar = core::cast_type<core::TypeVar>(typeSpec.type);
                    ENFORCE(asTypeVar != nullptr);
                    asTypeVar->sym = sym;
                    sym.data(ctx)->resultType = typeSpec.type;
                }
            }
        }
        if (sig.seen.overridable.exists()) {
            method.data(ctx)->flags.isOverridable = true;
        }
        if (sig.seen.override_.exists()) {
            method.data(ctx)->flags.isOverride = true;
        }
        if (sig.seen.final.exists()) {
            method.data(ctx)->flags.isFinal = true;
        }
        if (sig.seen.bind.exists()) {
            if (sig.bind == core::Symbols::MagicBindToAttachedClass()) {
                if (auto e = ctx.beginError(exprLoc, core::errors::Resolver::BindNonBlockParameter)) {
                    e.setHeader("Using `{}` is not permitted here", "bind");
                    e.addErrorNote("Only block arguments can use `{}`", "bind");
                }
            } else {
                method.data(ctx)->rebind = sig.bind;
            }
        }

        auto methodInfo = method.data(ctx);

        OverloadedMethodSigInformation info;
        if (usesArgumentForwardingSyntax(ctx, methodInfo, mdef, isOverloaded)) {
            if (auto e = ctx.beginError(exprLoc, core::errors::Resolver::InvalidMethodSignature)) {
                e.setHeader("Unsupported `{}` for argument forwarding syntax", "sig");
                e.addErrorLine(methodInfo->loc(), "Method declares argument forwarding here");
                e.addErrorNote("Rewrite the method as `def {}(*args, **kwargs, &blk)` to use a signature",
                               method.show(ctx));
            }
            return info;
        }

        // Get the parameters order from the signature
        vector<ParsedSig::ArgSpec> sigParams(sig.argTypes);

        vector<ast::Local const *> defParams; // Parameters order from the method declaration
        defParams.reserve(methodInfo->parameters.size());
        bool seenOptional = false;

        methodInfo->resultType = sig.returns;
        int i = -1;
        for (auto &param : methodInfo->parameters) {
            ++i;
            auto local = getArgLocal(ctx, param, mdef, i, isOverloaded);
            auto treeArgName = local->localVariable._name;
            ENFORCE(local != nullptr);

            // Check that optional keyword parameters are after all the required ones
            bool isKwd = param.flags.isKeyword;
            bool isReq = !param.flags.isBlock && !param.flags.isRepeated && !param.flags.isDefault;
            if (isKwd) {
                info.hasKwArgs = true;
                if (!isReq) {
                    seenOptional = true;
                } else if (seenOptional && isReq) {
                    if (auto e = ctx.state.beginError(param.loc, core::errors::Resolver::BadParameterOrdering)) {
                        e.setHeader(
                            "Malformed `{}`. Required parameter `{}` must be declared before all the optional ones",
                            "sig", treeArgName.show(ctx));
                        e.addErrorLine(ctx.locAt(exprLoc), "Signature");
                    }
                }
            }

            defParams.push_back(local);

            auto spec = absl::c_find_if(sig.argTypes, [&](const auto &spec) { return spec.name == treeArgName; });
            bool isSyntheticBlkArg = param.isSyntheticBlockParameter();
            bool isBlkArg = param.flags.isBlock;

            if (spec != sig.argTypes.end()) {
                ENFORCE(spec->type != nullptr);

                if (!isBlkArg && spec->rebind.exists()) {
                    if (auto e = ctx.beginError(spec->nameLoc, core::errors::Resolver::BindNonBlockParameter)) {
                        e.setHeader("Using `{}` is not permitted here", "bind");
                        e.addErrorNote("Only block arguments can use `{}`", "bind");
                    }
                }

                param.type = std::move(spec->type);
                // Passing in a noOp collector even though this call is used for error reporting,
                // because it's unlikely we'll add more details to a subtype check for T.nilable(Proc)
                if (isBlkArg && !core::Types::isSubType(ctx, param.type, core::Types::nilableProcClass())) {
                    if (auto e = ctx.beginError(spec->nameLoc, core::errors::Resolver::InvalidMethodSignature)) {
                        e.setHeader("Block argument type must be either `{}` or a `{}` type (and possibly nilable)",
                                    "Proc", "T.proc");
                        e.addErrorNote(
                            "Ruby allows classes to have custom `{}` methods to convert `{}`-passed arguments into\n"
                            "    `{}` objects, but even those methods must return `{}` objects.",
                            "to_proc", "&blk", "Proc", "Proc");

                        e.replaceWith("Change block type to `T.nilable(Proc)`", ctx.locAt(spec->typeLoc),
                                      "T.nilable(Proc)");
                    }
                    param.type = core::Types::untypedUntracked();
                }
                param.loc = ctx.locAt(spec->nameLoc);
                param.rebind = spec->rebind;
                sig.argTypes.erase(spec);
                // Since methods always have (synthesized if necessary) block arguments,
                // we need to record the explicit presence of a block arg from the sig here.
                if (isBlkArg) {
                    if (!info.args.has_value()) {
                        info.args.emplace();
                    }
                    if (!info.args->blkArg.has_value()) {
                        info.args->blkArg.emplace(param.deepCopy());
                    }
                }
            } else {
                if (!isBlkArg) {
                    info.hasMissingArgument = true;
                } else if (treeArgName == core::Names::implicitYield()) {
                    if (auto e = ctx.beginError(mdef.declLoc, core::errors::Resolver::UnnamedBlockParameter)) {
                        e.setHeader("Method `{}` uses `{}` but does not mention a block parameter", mdef.name.show(ctx),
                                    "yield");
                        e.addErrorLine(ctx.locAt(local->loc), "Detected implicit block parameter here");
                        if (mdef.params.size() > 1 && !sigParams.empty()) {
                            auto &beforeBlockParam = mdef.params[mdef.params.size() - 2];
                            auto mdefInsertLoc = beforeBlockParam.loc().copyEndWithZeroLength();
                            if (auto optionalParam = ast::cast_tree<ast::OptionalParam>(beforeBlockParam)) {
                                mdefInsertLoc = optionalParam->default_.loc().copyEndWithZeroLength();
                            }
                            e.addAutocorrect(core::AutocorrectSuggestion{
                                "Insert untyped block parameter",
                                {core::AutocorrectSuggestion::Edit{
                                     ctx.locAt(sigParams.back().typeLoc.copyEndWithZeroLength()), ", blk: T.untyped"},
                                 core::AutocorrectSuggestion::Edit{ctx.locAt(mdefInsertLoc), ", &blk"}}});
                        } else if (mdef.params.size() == 1 && sigParams.empty() && !sig.seen.params.exists() &&
                                   mdef.declLoc.exists() && !mdef.declLoc.empty() &&
                                   (sig.seen.returns.exists() || sig.seen.void_.exists())) {
                            auto paramsLoc = sig.seen.returns.exists() ? sig.seen.returns : sig.seen.void_;
                            auto declLoc = ctx.locAt(mdef.declLoc);
                            auto declLocStr = "(&blk)";
                            if (declLoc.source(ctx)->back() == ')') {
                                declLocStr = "&blk";
                                declLoc = declLoc.adjust(ctx, 0, -1);
                            }
                            declLoc = declLoc.copyEndWithZeroLength();
                            e.addAutocorrect(core::AutocorrectSuggestion{
                                "Insert untyped block parameter",
                                {core::AutocorrectSuggestion::Edit{ctx.locAt(paramsLoc.copyWithZeroLength()),
                                                                   "params(blk: T.untyped)."},
                                 core::AutocorrectSuggestion::Edit{declLoc, declLocStr}}});
                        }
                    }
                }

                if (param.type == nullptr) {
                    if (isBlkArg) {
                        // If we got a sig, and the MethodDef mentions `yield` but did not
                        // mention a blockArg, and the sig omits a type for the block arg, we
                        // can assume that this method does not take a block arg.
                        //
                        // We're using `bottom` instead of `nilClass` because `foo(&nil)` is valid.
                        param.type = core::Types::bottom();
                    } else {
                        param.type = core::Types::untyped(method);
                    }
                }

                // We silence the "type not specified" error when a sig does not mention the synthesized block arg.
                if (!isOverloaded && !isSyntheticBlkArg &&
                    (sig.seen.params.exists() || sig.seen.returns.exists() || sig.seen.void_.exists())) {
                    auto errLoc = local->loc.exists() ? local->loc : mdef.declLoc;
                    if (auto e = ctx.beginError(errLoc, core::errors::Resolver::InvalidMethodSignature)) {
                        e.setHeader("Malformed `{}`. Type not specified for parameter `{}`", "sig",
                                    param.parameterName(ctx));
                        if (sig.seen.params.exists()) {
                            e.addErrorLine(ctx.locAt(sig.seen.params), "Add it to the signature's `{}` here", "params");
                        } else {
                            e.addErrorLine(ctx.locAt(exprLoc), "Add it to the signature here");
                        }
                        if (errLoc != local->loc) {
                            // This MethodDef doesn't declare the parameter, but it was declared somewhere.
                            // This means the current MethodDefinition has a synthetic block param, but a different
                            // sig names it explicitly. The block param is the only param where this is special,
                            // because any other omission of a parameter would create MangleRename'd method
                            e.addErrorLine(param.loc, "Parameter `{}` declared here", param.parameterName(ctx));
                        }
                    }
                }
            }

            if (isOverloaded) {
                if (!info.args.has_value()) {
                    info.args.emplace();
                }
                if (param.flags.isKeyword) {
                    info.args->kwArgs.emplace_back(param.deepCopy());
                } else if (!param.flags.isBlock) {
                    info.args->posArgs.emplace_back(param.deepCopy());
                }
            }
        }

        for (const auto &spec : sig.argTypes) {
            info.allArgsMatched = false;
            if (auto e = ctx.beginError(spec.nameLoc, core::errors::Resolver::InvalidMethodSignature)) {
                e.setHeader("Unknown parameter name `{}`", spec.name.show(ctx));
                e.addErrorLine(ctx.locAt(mdef.declLoc), "Parameter not in method definition here");
            }
        }

        // Check params ordering match between signature and definition
        if (sig.argTypes.empty()) {
            int j = 0;
            for (const auto &spec : sigParams) {
                auto *param = defParams[j];
                auto sname = spec.name;
                auto dname = param->localVariable._name;
                // TODO(jvilk): Do we need to check .show? Typically NameRef equality is equal to string equality.
                if (sname != dname && sname.show(ctx) != dname.show(ctx)) {
                    info.allArgsMatched = false;
                    if (auto e = ctx.beginError(param->loc, core::errors::Resolver::BadParameterOrdering)) {
                        e.setHeader("Bad parameter ordering for `{}`, expected `{}` instead", dname.show(ctx),
                                    sname.show(ctx));
                        e.addErrorLine(ctx.locAt(spec.nameLoc), "Expected index in signature:");
                    }
                }
                j++;
            }
        }

        return info;
    }

    // Force errors from any signatures that didn't attach to methods.
    // `lastSigs` will always be empty after this function is called.
    void processLeftoverSigs(core::Context ctx, InlinedVector<ast::Send *, 1> &lastSigs) {
        if (!lastSigs.empty()) {
            // These sigs won't have been parsed, as there was no methods to
            // attach them to -- parse them here manually to force any errors.
            for (auto sig : lastSigs) {
                TypeSyntax::parseSigTop(ctx, *sig, core::Symbols::untyped());
            }

            if (auto e = ctx.beginError(lastSigs[0]->loc, core::errors::Resolver::InvalidMethodSignature)) {
                e.setHeader("Malformed `{}`. No method def following it", "sig");
            }

            lastSigs.clear();
        }
    }

    void processClassBody(core::Context ctx, ast::ClassDef &klass) {
        InlinedVector<ast::Send *, 1> lastSigs;
        for (auto &stat : klass.rhs) {
            processStatement(ctx, stat, lastSigs);
        }

        processLeftoverSigs(ctx, lastSigs);

        auto toRemove = remove_if(klass.rhs.begin(), klass.rhs.end(),
                                  [](ast::ExpressionPtr &stat) -> bool { return stat == nullptr; });
        klass.rhs.erase(toRemove, klass.rhs.end());
    }

    void processInsSeq(core::Context ctx, ast::InsSeq &seq) {
        InlinedVector<ast::Send *, 1> lastSigs;

        // Explicitly check in the contxt of the class, not <static-init>
        auto classCtx = ctx.withOwner(ctx.owner.enclosingClass(ctx));

        for (auto &stat : seq.stats) {
            processStatement(classCtx, stat, lastSigs);
        }
        if (!ast::isa_tree<ast::EmptyTree>(seq.expr)) {
            processStatement(classCtx, seq.expr, lastSigs);
        }

        processLeftoverSigs(classCtx, lastSigs);

        auto toRemove = remove_if(seq.stats.begin(), seq.stats.end(),
                                  [](ast::ExpressionPtr &stat) -> bool { return stat == nullptr; });
        seq.stats.erase(toRemove, seq.stats.end());
    }

    ParsedSig parseSig(core::Context ctx, core::ClassOrModuleRef sigOwner, const ast::Send &send,
                       ast::MethodDef &mdef) {
        auto blameSymbol = mdef.symbol;
        return TypeSyntax::parseSigTop(ctx.withOwner(sigOwner), send, blameSymbol);
    }

    void processStatement(core::Context ctx, ast::ExpressionPtr &stat, InlinedVector<ast::Send *, 1> &lastSigs) {
        typecase(
            stat,

            [&](ast::Send &send) {
                if (TypeSyntax::isSig(ctx, send)) {
                    if (!lastSigs.empty()) {
                        if (!ctx.file.data(ctx).permitOverloadDefinitions()) {
                            if (auto e = ctx.beginError(lastSigs[0]->loc, core::errors::Resolver::OverloadNotAllowed)) {
                                e.setHeader("Unused type annotation. No method def before next annotation");
                                e.addErrorLine(ctx.locAt(send.loc), "Type annotation that will be used instead");
                            }
                        }
                    }

                    lastSigs.emplace_back(&send);
                    return;
                }

                if (send.numPosArgs() == 1 && send.fun.isMethodDefModifierName()) {
                    processStatement(ctx, send.getPosArg(0), lastSigs);
                    return;
                }
            },

            [&](ast::MethodDef &mdef) {
                if constexpr (debug_mode) {
                    bool hasSig = !lastSigs.empty();
                    bool rewritten = mdef.flags.isRewriterSynthesized;
                    bool isRBI = ctx.file.data(ctx).isRBI();
                    if (hasSig) {
                        categoryCounterInc("method.sig", "true");
                    } else {
                        categoryCounterInc("method.sig", "false");
                    }
                    if (rewritten) {
                        categoryCounterInc("method.dsl", "true");
                    } else {
                        categoryCounterInc("method.dsl", "false");
                    }
                    if (isRBI) {
                        categoryCounterInc("method.rbi", "true");
                    } else {
                        categoryCounterInc("method.rbi", "false");
                    }
                    if (hasSig && !isRBI && !rewritten) {
                        counterInc("types.sig.human");
                    }
                }

                if (!lastSigs.empty()) {
                    if (ctx.file.data(ctx).originalSigil == core::StrictLevel::None &&
                        !lastSigs.front()->flags.isRewriterSynthesized) {
                        auto loc = lastSigs.front()->loc;
                        if (auto e = ctx.beginError(loc, core::errors::Resolver::SigInFileWithoutSigil)) {
                            e.setHeader("To use `{}`, this file must declare an explicit `{}` sigil (found: "
                                        "none). If you're not sure which one to use, start with `{}`",
                                        "sig", "# typed:", "# typed: false");
                        }
                    }

                    // process signatures in the context of either the current
                    // class, or the current singleton class, depending on if
                    // the current method is a self method.
                    core::ClassOrModuleRef sigOwner;
                    if (mdef.flags.isSelfMethod) {
                        sigOwner = ctx.owner.asClassOrModuleRef().data(ctx)->lookupSingletonClass(ctx);
                        // namer ensures that all method owners are defined.
                        ENFORCE_NO_TIMER(sigOwner.exists());
                    } else {
                        sigOwner = ctx.owner.asClassOrModuleRef();
                    }

                    if (lastSigs.size() == 1) {
                        auto &lastSig = lastSigs.front();
                        signatureJobs.emplace_back(ResolveSignatureJob{ctx.owner.asClassOrModuleRef(), &mdef,
                                                                       lastSig->loc,
                                                                       parseSig(ctx, sigOwner, *lastSig, mdef)});
                    } else {
                        bool isOverloaded = ctx.file.data(ctx).permitOverloadDefinitions();
                        InlinedVector<OverloadedMethodSignature, 2> sigs;
                        for (auto &lastSig : lastSigs) {
                            auto sig = parseSig(ctx, sigOwner, *lastSig, mdef);
                            vector<bool> paramsToKeep;
                            if (isOverloaded) {
                                for (auto &paramTree : mdef.params) {
                                    const auto local = ast::MK::arg2Local(paramTree);
                                    auto treeParamName = local->localVariable._name;
                                    ENFORCE(local != nullptr);
                                    paramsToKeep.emplace_back(absl::c_find_if(sig.argTypes, [&](auto &spec) {
                                                                  return spec.name == treeParamName;
                                                              }) != sig.argTypes.end());
                                }
                            }
                            sigs.emplace_back(OverloadedMethodSignature{lastSig->loc, move(sig), move(paramsToKeep)});
                        }

                        multiSignatureJobs.emplace_back(ResolveMultiSignatureJob{ctx.owner.asClassOrModuleRef(), &mdef,
                                                                                 isOverloaded, std::move(sigs)});
                    }

                    lastSigs.clear();
                } else {
                    handleAbstractMethod(ctx, mdef, nullptr);
                }
            },

            [&](const ast::ExpressionPtr &e) {});
    }

    static bool hasCompatibleOverloadedSigsWithKwArgs(const core::GlobalState &gs, core::ClassOrModuleRef owner,
                                                      int numSigs, const OverloadedMethodSigInformation &info,
                                                      const vector<OverloadedMethodArgInformation> &args) {
        if (numSigs != 2) {
            return false;
        }
        if (!info.allArgsMatched) {
            return false;
        }
        if (info.hasMissingArgument) {
            return false;
        }

        const auto &argv0 = args[0];
        const auto &argv1 = args[1];

        // Unlike std::equal, absl::c_equal will test for equal sizes.
        auto argsEqual = [&gs, owner](const auto &arg0, const auto &arg1) {
            if (arg0.name != arg1.name) {
                return false;
            }
            auto arg0type = core::Types::resultTypeAsSeenFromSelf(gs, arg0.type, owner);
            auto arg1type = core::Types::resultTypeAsSeenFromSelf(gs, arg1.type, owner);
            return core::Types::equiv(gs, arg0type, arg1type);
        };

        // TODO(froydnj) better error messages for users trying to provide overloads with kwargs?
        if (!absl::c_equal(argv0.posArgs, argv1.posArgs, argsEqual)) {
            return false;
        }
        if (!absl::c_equal(argv0.kwArgs, argv1.kwArgs, argsEqual)) {
            return false;
        }
        return ((argv0.blkArg.has_value() && !argv1.blkArg.has_value()) ||
                (!argv0.blkArg.has_value() && argv1.blkArg.has_value()));
    }

public:
    static void resolveMultiSignatureJob(core::MutableContext ctx, ResolveMultiSignatureJob &job) {
        auto &sigs = job.sigs;
        auto &mdef = *job.mdef;
        ENFORCE_NO_TIMER(sigs.size() > 1);

        prodCounterInc("types.sig.count");

        bool isOverloaded = job.isOverloaded;
        auto originalName = mdef.symbol.data(ctx)->name;

        // Propagate the overloadedness to the original definition's symbol.
        mdef.symbol.data(ctx)->flags.isOverloaded = isOverloaded;

        // Unique overload names must have an index that's > 0 associated with them, so we start `i` at `0` to ensure
        // that the first iteration of the loop it's at `1`.
        int i = 0;
        optional<OverloadedMethodSigInformation> combinedInfo;
        vector<OverloadedMethodArgInformation> args;
        for (auto &sig : sigs) {
            i++;
            core::MethodRef overloadSym;
            if (isOverloaded) {
                auto loc = ctx.locAt(sig.loc);
                overloadSym = ctx.state.enterNewMethodOverload(loc, mdef.symbol, originalName, i, sig.argsToKeep);
                overloadSym.data(ctx)->addLoc(ctx, loc);

                overloadSym.data(ctx)->setMethodVisibility(mdef.symbol.data(ctx)->methodVisibility());
                overloadSym.data(ctx)->intrinsicOffset = mdef.symbol.data(ctx)->intrinsicOffset;
                // We don't mark the last sig as overloaded to indicate that this is the last one in the chain.
                if (i != sigs.size()) {
                    overloadSym.data(ctx)->flags.isOverloaded = true;
                }
            } else {
                overloadSym = mdef.symbol;
            }
            auto info = fillInInfoFromSig(ctx, overloadSym, sig.loc, sig.sig, isOverloaded, mdef);
            if (info.args.has_value()) {
                args.emplace_back(std::move(*info.args));
            } else {
                // Add an empty kwargs vector.
                args.emplace_back();
            }
            if (combinedInfo.has_value()) {
                combinedInfo->merge(info);
            } else {
                combinedInfo.emplace(std::move(info));
            }
        }

        // We permit keyword arguments for overloaded methods only in the following case:
        //
        // * There are only two signatures;
        // * They differ solely in the presence of a block argument.
        //
        // This usually comes up in the standard library (e.g. `String#each_line`).
        ENFORCE(combinedInfo.has_value());
        if (isOverloaded && combinedInfo->hasKwArgs) {
            if (!hasCompatibleOverloadedSigsWithKwArgs(ctx, mdef.symbol.data(ctx)->owner, sigs.size(), *combinedInfo,
                                                       args)) {
                for (auto &argv : args) {
                    for (auto &arg : argv.kwArgs) {
                        if (auto e = ctx.state.beginError(arg.loc, core::errors::Resolver::InvalidMethodSignature)) {
                            e.setHeader("Malformed `{}`. Overloaded functions cannot have keyword arguments:  `{}`",
                                        "sig", arg.name.show(ctx));
                        }
                    }
                }
            }
        }
        handleAbstractMethod(ctx, mdef, nullptr);
    }
    static void resolveSignatureJob(core::MutableContext ctx, ResolveSignatureJob &job) {
        prodCounterInc("types.sig.count");
        auto &mdef = *job.mdef;
        bool isOverloaded = false;
        fillInInfoFromSig(ctx, mdef.symbol, job.loc, job.sig, isOverloaded, mdef);
        handleAbstractMethod(ctx, mdef, &job.sig);
    }

    // `sig == nullptr` implies overloaded sig or no sig
    static void handleAbstractMethod(core::Context ctx, ast::MethodDef &mdef, const ParsedSig *sig) {
        if (mdef.symbol.data(ctx)->flags.isAbstract) {
            if (!ast::isa_tree<ast::EmptyTree>(mdef.rhs)) {
                if (auto e = ctx.beginError(mdef.rhs.loc(), core::errors::Resolver::AbstractMethodWithBody)) {
                    e.setHeader("Abstract methods must not contain any code in their body");
                    if (mdef.flags.isAttrBestEffortUIOnly) {
                        // This isAttrBestEffortUIOnly is fine because we're not using it to compute
                        // a load-bearing semantic property (e.g., the error itself is still
                        // reported by checking whether the body is empty). Referencing it here to
                        // generate an autocorrect is fine, because autocorrects are already best effort.
                        e.replaceWith("Define via `def`", ctx.locAt(mdef.loc), "def {}; end",
                                      mdef.symbol.data(ctx)->name.show(ctx));
                    } else {
                        e.replaceWith("Delete the body", ctx.locAt(mdef.rhs.loc()), "");
                    }
                }
            }
            if (!mdef.symbol.data(ctx)->owner.data(ctx)->flags.isAbstract) {
                if (auto e = ctx.beginError(mdef.declLoc, core::errors::Resolver::AbstractMethodOutsideAbstract)) {
                    e.setHeader("Before declaring an abstract method, you must mark your class/module "
                                "as abstract using `abstract!` or `interface!`");
                    if (sig != nullptr && sig->seen.sig.exists()) {
                        auto sigLoc = ctx.locAt(sig->seen.sig);
                        auto [insertLoc, padding] = sigLoc.findStartOfIndentation(ctx);
                        auto spaces = string(padding, ' ');
                        auto needsExtendTHelpers = false;
                        if (ctx.owner.isClassOrModule()) {
                            // Defensive, if it's not a class or module don't bother checking hierarchy
                            auto singletonClass = ctx.owner.asClassOrModuleRef().data(ctx)->lookupSingletonClass(ctx);
                            if (singletonClass.exists()) {
                                needsExtendTHelpers =
                                    !singletonClass.data(ctx)->derivesFrom(ctx, core::Symbols::T_Helpers());
                            }
                        }
                        e.replaceWith("Insert `abstract!`", insertLoc, "{}abstract!\n\n{}",
                                      needsExtendTHelpers ? fmt::format("extend T::Helpers\n\n{}", spaces) : "",
                                      spaces);
                    }
                }
            }
        } else if (mdef.symbol.data(ctx)->owner.data(ctx)->flags.isInterface) {
            if (auto e = ctx.beginError(mdef.declLoc, core::errors::Resolver::ConcreteMethodInInterface)) {
                e.setHeader("All methods in an interface must be declared abstract");
                if (sig != nullptr) {
                    auto insertLoc = sig->seen.params.exists()  ? sig->seen.params
                                     : sig->seen.void_.exists() ? sig->seen.void_
                                                                : sig->seen.returns;
                    insertLoc = insertLoc.copyWithZeroLength();
                    if (insertLoc.exists()) {
                        e.replaceWith("Make abstract", ctx.locAt(insertLoc), "abstract.");
                    }
                }
            }
        }
    }

    void postTransformClassDef(core::Context ctx, ast::ExpressionPtr &tree) {
        auto &klass = ast::cast_tree_nonnull<ast::ClassDef>(tree);
        processClassBody(ctx.withOwner(klass.symbol), klass);
    }

    void postTransformInsSeq(core::Context ctx, ast::ExpressionPtr &tree) {
        processInsSeq(ctx, ast::cast_tree_nonnull<ast::InsSeq>(tree));
    }
};

class ResolveSanityCheckWalk {
public:
    void postTransformClassDef(core::Context ctx, const ast::ClassDef &original) {
        ENFORCE(original.symbol != core::Symbols::todo(), "These should have all been resolved: {}",
                original.toStringWithTabs(ctx));
        ENFORCE(original.symbol.lookupStaticInit(ctx).exists());
    }
    void postTransformMethodDef(core::Context ctx, const ast::MethodDef &original) {
        ENFORCE(original.symbol != core::Symbols::todoMethod(), "These should have all been resolved: {}",
                original.toStringWithTabs(ctx));
    }
    void postTransformUnresolvedConstantLit(core::Context ctx, const ast::UnresolvedConstantLit &tree) {
        ENFORCE(false, "These should have all been removed: {}", tree.toStringWithTabs(ctx));
    }
    void postTransformUnresolvedIdent(core::Context ctx, const ast::UnresolvedIdent &original) {
        ENFORCE(original.kind != ast::UnresolvedIdent::Kind::Local, "{} should have been removed by local_vars",
                original.toStringWithTabs(ctx));
    }
    void postTransformConstantLit(core::Context ctx, const ast::ConstantLit &original) {
        ENFORCE(ResolveConstantsWalk::isAlreadyResolved(ctx, original));
    }
};

vector<ast::ParsedFile> resolveSigs(core::GlobalState &gs, vector<ast::ParsedFile> trees, WorkerPool &workers) {
    Timer timeit(gs.tracer(), "resolver.sigs_vars_and_flatten");
    auto inputq = make_shared<ConcurrentBoundedQueue<ast::ParsedFile>>(trees.size());
    auto outputq = make_shared<BlockingBoundedQueue<ResolveSignaturesWalk::ResolveSignaturesWalkResult>>(trees.size());

    for (auto &tree : trees) {
        inputq->push(move(tree), 1);
    }

    trees.clear();

    workers.multiplexJob("resolveSignaturesWalk", [&gs = as_const(gs), inputq, outputq]() -> void {
        ResolveSignaturesWalk walk;
        ResolveSignaturesWalk::ResolveSignaturesWalkResult output;
        ast::ParsedFile job;
        for (auto result = inputq->try_pop(job); !result.done(); result = inputq->try_pop(job)) {
            if (result.gotItem()) {
                core::Context ctx(gs, core::Symbols::root(), job.file);
                ast::ShallowWalk::apply(ctx, walk, job.tree);
                if (!walk.signatureJobs.empty() || !walk.multiSignatureJobs.empty()) {
                    output.fileSigs.emplace_back(ResolveSignaturesWalk::ResolveFileSignatures{
                        job.file, move(walk.signatureJobs), move(walk.multiSignatureJobs)});
                }
                output.trees.emplace_back(move(job));
            }
        }
        if (!output.trees.empty()) {
            auto count = output.trees.size();
            outputq->push(move(output), count);
        }
    });

    vector<ResolveSignaturesWalk::ResolveFileSignatures> combinedFileJobs;
    {
        ResolveSignaturesWalk::ResolveSignaturesWalkResult threadResult;
        for (auto result = outputq->wait_pop_timed(threadResult, WorkerPool::BLOCK_INTERVAL(), gs.tracer());
             !result.done();
             result = outputq->wait_pop_timed(threadResult, WorkerPool::BLOCK_INTERVAL(), gs.tracer())) {
            if (result.gotItem()) {
                trees.insert(trees.end(), make_move_iterator(threadResult.trees.begin()),
                             make_move_iterator(threadResult.trees.end()));
                combinedFileJobs.insert(combinedFileJobs.end(), make_move_iterator(threadResult.fileSigs.begin()),
                                        make_move_iterator(threadResult.fileSigs.end()));
            }
        }
    }

    // We need to define sigs in a stable order since, when there are conflicting sigs in multiple RBI files, the last
    // sig 'wins'.
    fast_sort(
        combinedFileJobs,
        [&](const ResolveSignaturesWalk::ResolveFileSignatures &left,
            const ResolveSignaturesWalk::ResolveFileSignatures &right) -> bool { return left.file < right.file; });

    {
        Timer timeit(gs.tracer(), "resolver.resolve_sigs");
        for (auto &file : combinedFileJobs) {
            for (auto &job : file.sigs) {
                core::MutableContext ctx(gs, job.owner, file.file);
                ResolveSignaturesWalk::resolveSignatureJob(ctx, job);
            }
            for (auto &job : file.multiSigs) {
                core::MutableContext ctx(gs, job.owner, file.file);
                ResolveSignaturesWalk::resolveMultiSignatureJob(ctx, job);
            }
        }
    }

    return trees;
}
void sanityCheck(const core::GlobalState &gs, vector<ast::ParsedFile> &trees) {
    SLOW_DEBUG_ONLY({
        Timer timeit(gs.tracer(), "resolver.sanity_check");
        ResolveSanityCheckWalk sanity;
        for (auto &tree : trees) {
            core::Context ctx(gs, core::Symbols::root(), tree.file);
            ENFORCE(tree.tree);
            ast::ConstTreeWalk::apply(ctx, sanity, tree.tree);
        }
    });
}

void verifyLinearizationComputed(const core::GlobalState &gs) {
    DEBUG_ONLY(for (auto i = 1; i < gs.classAndModulesUsed(); i++) {
        core::ClassOrModuleRef sym(gs, i);
        // If class is not marked as 'linearization computed', then we added a mixin to it since the last slow path.
        ENFORCE_NO_TIMER(sym.data(gs)->flags.isLinearizationComputed, "{}", sym.toString(gs));
    })
}

} // namespace

ast::ParsedFilesOrCancelled Resolver::run(core::GlobalState &gs, vector<ast::ParsedFile> trees, WorkerPool &workers) {
    const auto &epochManager = *gs.epochManager;
    {
        auto result = ResolveConstantsWalk::resolveConstants(gs, std::move(trees), workers);
        if (!result.hasResult()) {
            return result;
        }
        trees = std::move(result.result());
    }
    finalizeAncestors(gs);
    if (epochManager.wasTypecheckingCanceled()) {
        return ast::ParsedFilesOrCancelled::cancel(move(trees), workers);
    }
    auto computeAllSymbols = nullopt;
    finalizeSymbols(gs, computeAllSymbols);
    if (epochManager.wasTypecheckingCanceled()) {
        return ast::ParsedFilesOrCancelled::cancel(move(trees), workers);
    }

    // TODO(jez) Ideally, we would be able to mark the symbol table frozen and call updateSymbolTableOffsets() here.
    //
    // `symbolTableFrozen` is only checked when entering/deleting symbols (not any other mutable
    // symbol table operations.) updateSymbolTableOffsets makes GlobalState remember the new count
    // of all symbol kinds. Since we're not going to call `finalizeAncestors`/`finalizeSymbols`
    // again for this strata, we need it to be the case that we don't introduce new symbols which
    // would need to be finalized.
    //
    // That is not true today: both `ResolveTypeMembersAndFieldsWalk::run` and `resolveSigs` enter
    // symbols (method overloads, type parameters, and method aliases at time of writing). Today it
    // just so happens that those symbol kinds are not the symbols that we care about in
    // `finalizeAncestors` / `finalizeSymbols`. But it would be ideal to be able to ENFORCE (via
    // gs.freezeSymbolTable()) that no errant symbols are entered via those (and future) phases.

    auto rtmafResult = ResolveTypeMembersAndFieldsWalk::run(gs, std::move(trees), workers, computeAllSymbols);
    if (epochManager.wasTypecheckingCanceled()) {
        return ast::ParsedFilesOrCancelled::cancel(move(rtmafResult.trees), workers);
    }

    auto result = resolveSigs(gs, std::move(rtmafResult.trees), workers);
    ResolveTypeMembersAndFieldsWalk::resolvePendingCastItems(gs, rtmafResult.todoResolveCastItems);
    sanityCheck(gs, result);

    // Update offsets for the next stratum.
    gs.updateSymbolTableOffsets();

    return result;
}

ast::ParsedFilesOrCancelled Resolver::runIncremental(core::GlobalState &gs, vector<ast::ParsedFile> trees,
                                                     bool ranIncrementalNamer, WorkerPool &workers,
                                                     absl::Span<const core::ClassOrModuleRef> symbolsToRecompute) {
    {
        auto result = ResolveConstantsWalk::resolveConstants(gs, std::move(trees), workers);
        if (!result.hasResult()) {
            return result;
        }
        trees = std::move(result.result());
    }
    // NOTE: Linearization does not need to be recomputed as we do not mutate mixins() during incremental resolve.
    verifyLinearizationComputed(gs);
    // (verifyLinearizationComputed vs finalizeAncestors is currently the only difference between
    // `run` and `runIncremental`. If we ever change the fast path in a way that needs linearization
    // to be recomputed, we can simply make `runIncremental` be `run`.)
    // Note: While this ^ is technically true from a correctness perspective, finalizeSymbols is too
    // slow to run on all fast path edits, and so is skipped for performance (unless required).
    // If we had a faster/incremental way to do finalizeSymbols, we could maybe start
    // unconditionally finalizing symbols again, and then the above note about lineraization would apply.
    if (ranIncrementalNamer) {
        Resolver::finalizeSymbols(gs, symbolsToRecompute);
    }
    auto rtmafResult = ResolveTypeMembersAndFieldsWalk::run(gs, std::move(trees), workers, symbolsToRecompute);
    auto result = resolveSigs(gs, std::move(rtmafResult.trees), workers);
    ResolveTypeMembersAndFieldsWalk::resolvePendingCastItems(gs, rtmafResult.todoResolveCastItems);
    sanityCheck(gs, result);
    // This check is FAR too slow to run on large codebases, especially with sanitizers on.
    // But it can be super useful to uncomment when debugging certain issues.
    // ctx.state.sanityCheck();

    return result;
}

vector<ast::ParsedFile> Resolver::runConstantResolution(core::GlobalState &gs, vector<ast::ParsedFile> trees,
                                                        WorkerPool &workers) {
    auto result = ResolveConstantsWalk::resolveConstants(gs, std::move(trees), workers);
    ENFORCE(result.hasResult());
    trees = std::move(result.result());
    sanityCheck(gs, trees);

    return trees;
}

} // namespace sorbet::resolver
