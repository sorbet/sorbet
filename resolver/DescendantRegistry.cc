#include "resolver/DescendantRegistry.h"
#include "absl/algorithm/container.h"
#include "absl/strings/strip.h"
#include "core/core.h"
#include "core/errors/resolver.h"

using namespace std;

namespace sorbet::resolver {

namespace {

// Normalizes a path for the `file` argument of `T::Descendants.register`, so that it matches the path that Sorbet
// shows in error messages, regardless of how the file was passed on the command line.
string_view trackedDescendantPath(const core::GlobalState &gs, string_view path) {
    path = gs.getPrintablePath(path);
    absl::ConsumePrefix(&path, "./");
    return path;
}

// Returns the class or module that an argument to `T::Descendants.register` statically resolves to, if any.
core::ClassOrModuleRef registeredClassOrModule(const core::GlobalState &gs, const ast::ExpressionPtr &arg) {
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

// A parsed value from the hash passed to `T::Descendants.register`: either `"path"` or `["path", :abstract]`.
struct RegisteredFile {
    const ast::Literal *path;
    bool isAbstract;
};

optional<RegisteredFile> parseRegisteredFile(const ast::ExpressionPtr &value) {
    if (const auto path = ast::cast_tree<ast::Literal>(value); path != nullptr && path->isString()) {
        return RegisteredFile{path, false};
    }

    const auto array = ast::cast_tree<ast::Array>(value);
    if (array == nullptr || array->elems.size() != 2) {
        return nullopt;
    }
    const auto path = ast::cast_tree<ast::Literal>(array->elems[0]);
    const auto marker = ast::cast_tree<ast::Literal>(array->elems[1]);
    if (path == nullptr || !path->isString() || marker == nullptr || !marker->isSymbol() ||
        marker->asSymbol() != core::Names::abstract()) {
        return nullopt;
    }
    return RegisteredFile{path, true};
}

// Whether `sym` must be marked `:abstract` when registered. `T::Enum` subclasses are abstract, but aren't marked.
bool mustBeMarkedAbstract(const core::GlobalState &gs, core::ClassOrModuleRef sym) {
    const auto data = sym.data(gs);
    return data->flags.isAbstract && data->superClass() != core::Symbols::T_Enum();
}

// The kind argument to `T::Descendants.register` that matches `sym`.
core::NameRef registeredKind(const core::GlobalState &gs, core::ClassOrModuleRef sym) {
    return sym.data(gs)->isModule() ? core::Names::module_() : core::Names::class_();
}

} // namespace

void resolveTrackDescendant(core::GlobalState &gs, const ResolveTrackDescendantItem &todo,
                            TrackedDescendantRegistrations &registrations) {
    const auto *send = todo.send;
    const auto loc = core::Loc(todo.file, send->loc);
    if (!todo.file.data(gs).hasDescendantsRegistryPath(gs)) {
        if (auto e = gs.beginError(loc, core::errors::Resolver::InvalidDescendantRegistration)) {
            e.setHeader("`{}` can only be called in a file named `{}`", send->fun.show(gs),
                        gs.packageDB().descendantsRegistryFilename());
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

    const auto &kindArg = send->getPosArg(1);
    const auto kindLoc = core::Loc(todo.file, kindArg.loc());
    const auto kindLit = ast::cast_tree<ast::Literal>(kindArg);
    if (kindLit == nullptr || !kindLit->isSymbol() ||
        (kindLit->asSymbol() != core::Names::class_() && kindLit->asSymbol() != core::Names::module_())) {
        if (auto e = gs.beginError(kindLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
            e.setHeader("Expected `{}` or `{}` as the second argument to `{}`", ":class", ":module",
                        send->fun.show(gs));
        }
        return;
    }
    const auto expectedKind = registeredKind(gs, superclassSym);
    if (kindLit->asSymbol() != expectedKind) {
        // Still register the subclasses in this call, so that they don't also report errors.
        if (auto e = gs.beginError(kindLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
            e.setHeader("`{}` is a {}, not a {}", superclassSym.show(gs), expectedKind.show(gs),
                        kindLit->asSymbol().show(gs));
            e.replaceWith(fmt::format("Replace with `:{}`", expectedKind.show(gs)), kindLoc, ":{}",
                          expectedKind.show(gs));
        }
    }

    const auto &subclassesArg = send->getPosArg(2);
    const auto subclasses = ast::cast_tree<ast::Hash>(subclassesArg);
    if (subclasses == nullptr) {
        const auto subclassesLoc = core::Loc(todo.file, subclassesArg.loc());
        if (auto e = gs.beginError(subclassesLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
            e.setHeader("Expected a hash literal mapping subclasses to file paths as the third argument to `{}`",
                        send->fun.show(gs));
        }
        return;
    }

    const auto curPkgName = gs.packageDB().getPackageNameForFile(todo.file);
    const auto [prev, inserted] = registrations.try_emplace(make_pair(superclassSym, curPkgName), loc);
    if (!inserted) {
        // Still register the subclasses in this call, so that they don't also report errors.
        if (auto e = gs.beginError(loc, core::errors::Resolver::InvalidDescendantRegistration)) {
            e.setHeader("Descendants of `{}` have already been registered in this package", superclassSym.show(gs));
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
        const auto registeredFile = parseRegisteredFile(fileArg);
        if (!registeredFile.has_value()) {
            if (auto e = gs.beginError(fileLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
                e.setHeader("Expected a string file path, or `{}`, for `{}`", "[\"<path>\", :abstract]",
                            subclassSym.show(gs));
            }
            continue;
        }

        const auto subclassDefLoc = subclassSym.data(gs)->loc();
        const auto subclassDefLocFile = subclassDefLoc.file();

        const auto subclassPkgName = gs.packageDB().getPackageNameForFile(subclassDefLocFile);
        if (subclassPkgName != curPkgName) {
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

        const auto fileStr = trackedDescendantPath(gs, registeredFile->path->asString().shortName(gs));
        const auto subclassPath = trackedDescendantPath(gs, subclassDefLocFile.data(gs).path());
        if (fileStr != subclassPath) {
            if (auto e = gs.beginError(fileLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
                e.setHeader("`{}` is defined in `{}`, not in `{}`", subclassSym.show(gs), subclassPath, fileStr);
            }
            continue;
        }

        const auto markAbstract = mustBeMarkedAbstract(gs, subclassSym);
        if (markAbstract != registeredFile->isAbstract) {
            if (auto e = gs.beginError(fileLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
                if (markAbstract) {
                    e.setHeader("`{}` is abstract, so it must be registered as `{}`", subclassSym.show(gs),
                                fmt::format("[\"{}\", :abstract]", subclassPath));
                    e.replaceWith("Mark as abstract", fileLoc, "[\"{}\", :abstract]", subclassPath);
                } else if (subclassData->flags.isAbstract) {
                    e.setHeader("`{}` is a `{}`, so it must not be marked `{}`", subclassSym.show(gs), "T::Enum",
                                ":abstract");
                    e.replaceWith("Remove `:abstract`", fileLoc, "\"{}\"", subclassPath);
                } else {
                    e.setHeader("`{}` isn't abstract, so it must not be marked `{}`", subclassSym.show(gs),
                                ":abstract");
                    e.replaceWith("Remove `:abstract`", fileLoc, "\"{}\"", subclassPath);
                }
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

void checkTrackedDescendant(core::GlobalState &gs, core::ClassOrModuleRef superclass, core::ClassOrModuleRef subclass) {
    // If the module `superclass` is also included through another mixin, `subclass` is registered against that mixin
    // instead. Classes only ever reach here as the direct superclass.
    if ((superclass.data(gs)->isModule() && subclass.data(gs)->transitivelyDerivesFromModule(gs, superclass)) ||
        absl::c_contains(subclass.data(gs)->trackedSuperclasses(), superclass)) {
        return;
    }

    const auto subclassLoc = subclass.data(gs)->loc();
    if (gs.packageDB().descendantsRegistryIgnoreTrackingInTests() && subclassLoc.file().data(gs).isTestPath()) {
        return;
    }

    if (auto e = gs.beginError(subclassLoc, core::errors::Resolver::UntrackedDescendant)) {
        e.setHeader("`{}` is a descendant of tracked class or module `{}` but isn't registered", subclass.show(gs),
                    superclass.show(gs));
        const auto subclassPath = trackedDescendantPath(gs, subclassLoc.file().data(gs).path());
        const auto file = mustBeMarkedAbstract(gs, subclass) ? fmt::format("[\"{}\", :abstract]", subclassPath)
                                                             : fmt::format("\"{}\"", subclassPath);
        e.addErrorNote("add `{} => {}` to T::Descendants.register({}, :{}, ...) in `{}` in this package",
                       subclass.show(gs), file, superclass.show(gs), registeredKind(gs, superclass).show(gs),
                       gs.packageDB().descendantsRegistryFilename());
    }
}

} // namespace sorbet::resolver
