#ifndef SORBET_RESOLVER_DESCENDANT_REGISTRY_H
#define SORBET_RESOLVER_DESCENDANT_REGISTRY_H

#include "ast/ast.h"
#include "common/common.h"
#include "core/packages/MangledName.h"

namespace sorbet::resolver {

// A `T::Descendants.register` call, to be validated once all of its arguments are resolved.
struct ResolveTrackDescendantItem {
    core::FileRef file;
    const ast::Send *send;
};

// Maps a tracked superclass and a package to the `T::Descendants.register` call that registers the superclass's
// descendants in that package.
using TrackedDescendantRegistrations =
    UnorderedMap<std::pair<core::ClassOrModuleRef, core::packages::MangledName>, core::Loc>;

// Validates a `T::Descendants.register` call, reporting errors for anything invalid, and records each validly
// registered subclass against the superclass.
void resolveTrackDescendant(core::GlobalState &gs, const ResolveTrackDescendantItem &todo,
                            TrackedDescendantRegistrations &registrations);

// Reports an error if `subclass`, which directly descends from the tracked `superclass`, isn't registered against it.
// Must be called after all registrations have been resolved.
void checkTrackedDescendant(core::GlobalState &gs, core::ClassOrModuleRef superclass, core::ClassOrModuleRef subclass);

} // namespace sorbet::resolver

#endif
