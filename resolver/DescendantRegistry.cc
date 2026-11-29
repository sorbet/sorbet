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
        const auto fileStrLit = ast::cast_tree<ast::Literal>(fileArg);
        if (fileStrLit == nullptr || !fileStrLit->isString()) {
            if (auto e = gs.beginError(fileLoc, core::errors::Resolver::InvalidDescendantRegistration)) {
                e.setHeader("Expected a string file path for `{}`", subclassSym.show(gs));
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

        const auto fileStr = trackedDescendantPath(gs, fileStrLit->asString().shortName(gs));
        const auto subclassPath = trackedDescendantPath(gs, subclassDefLocFile.data(gs).path());
        if (fileStr != subclassPath) {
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
        e.addErrorNote("add `{} => \"{}\"` to T::Descendants.register({}, ...) in `{}` in this package",
                       subclass.show(gs), trackedDescendantPath(gs, subclassLoc.file().data(gs).path()),
                       superclass.show(gs), gs.packageDB().descendantsRegistryFilename());
    }
}

} // namespace sorbet::resolver
