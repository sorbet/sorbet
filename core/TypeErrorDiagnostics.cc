#include "core/TypeErrorDiagnostics.h"
#include "absl/algorithm/container.h"
#include "absl/strings/str_join.h"
#include "core/errors/infer.h"

using namespace std;

namespace sorbet::core {

void TypeErrorDiagnostics::maybeAutocorrect(const GlobalState &gs, ErrorBuilder &e, Loc loc,
                                            const TypeConstraint &constrOrig, const TypePtr &expectedType,
                                            const TypePtr &actualType) {
    if (!loc.exists()) {
        return;
    }

    if (gs.suggestUnsafe.has_value()) {
        e.replaceWith(fmt::format("Wrap in `{}`", *gs.suggestUnsafe), loc, "{}({})", *gs.suggestUnsafe,
                      loc.source(gs).value());
    } else {
        // Duplicate the current constraint, so that we don't record any additional constraints
        // simply from trying to generate autocorrects, and then solve it so that each additional
        // heuristic here doesn't interfere with later heuristics.
        auto constr = constrOrig.deepCopy();
        if (!constr->solve(gs)) {
            // Constraint already doesn't solve. This will be an error later in infer.
            // For now, let's just give up on our type-driven autocorrects.
            return;
        }

        // `dropNil` expands a sealed module into the union of its subclasses, so `withoutNil` can be
        // a subtype of `expectedType` even when `actualType` never admitted `nil`. Only suggest
        // `T.must` when there was a `nil` to remove.
        auto canBeNil = Types::isSubTypeUnderConstraint(gs, *constr, Types::nilClass(), actualType,
                                                        UntypedMode::AlwaysCompatible, ErrorSection::Collector::NO_OP);
        auto withoutNil = Types::dropNil(gs, actualType);
        if (canBeNil && !withoutNil.isBottom() &&
            Types::isSubTypeUnderConstraint(gs, *constr, withoutNil, expectedType, UntypedMode::AlwaysCompatible,
                                            ErrorSection::Collector::NO_OP)) {
            e.replaceWith("Wrap in `T.must`", loc, "T.must({})", loc.source(gs).value());
        } else if (isa_type<MetaType>(actualType) && !isa_type<MetaType>(expectedType) &&
                   core::Types::isSubTypeUnderConstraint(
                       gs, *constr, core::Symbols::T_Types_Base().data(gs)->externalType(), expectedType,
                       UntypedMode::AlwaysCompatible, ErrorSection::Collector::NO_OP)) {
            e.replaceWith("Wrap in `T::Utils.coerce`", loc, "T::Utils.coerce({})", loc.source(gs).value());
        }
    }
}

void TypeErrorDiagnostics::maybeInsertElse(const GlobalState &gs, ErrorBuilder &e, Loc loc, ClassOrModuleRef self) {
    if (loc.adjustLen(gs, 0, 3).source(gs) != "end") {
        return;
    }

    string body;
    if (gs.suggestUnsafe.has_value()) {
        body = fmt::format("{}(nil)", *gs.suggestUnsafe);
    } else if (self.exists() && self.data(gs)->findMethodTransitive(gs, Names::raise()).exists()) {
        // Usually `Kernel#raise`. If it's some other `raise`, the user can fix any error that calling it reports.
        body = "raise(\"unimplemented!\")";
    } else {
        // `self` doesn't inherit from `Kernel` (e.g., it's a module or a `BasicObject`). In a
        // `BasicObject`, even `Kernel` has to be written as `::Kernel`.
        body = "::Kernel.raise(\"unimplemented!\")";
    }

    auto title = fmt::format("Insert `else {}`", body);
    auto [startOfLine, indentation] = loc.findStartOfIndentation(gs);
    if (startOfLine == loc) {
        // The `end` starts its own line, so give the `else` its own lines too, indented like the `end`.
        auto indent = Loc(loc.file(), loc.beginPos() - indentation, loc.beginPos()).source(gs).value();
        e.replaceWith(title, loc, "else\n{}  {}\n{}", indent, body, indent);
    } else {
        e.replaceWith(title, loc, "else {} ", body);
    }
}

void TypeErrorDiagnostics::insertTypeArguments(const GlobalState &gs, ErrorBuilder &e, ClassOrModuleRef klass,
                                               core::Loc replaceLoc) {
    // if we're looking at `Array`, we want the autocorrect to include `T::`, but we don't need to
    // if we're already looking at `T::Array` instead.
    klass = klass.maybeUnwrapBuiltinGenericForwarder();
    auto typePrefixSym = klass.forwarderForBuiltinGeneric();

    auto loc = replaceLoc;
    if (loc.exists()) {
        if (klass == core::Symbols::Hash() || klass == core::Symbols::T_Hash()) {
            // Hash is special because it has arity 3 but you're only supposed to write the first 2
            if (typePrefixSym.exists()) {
                e.replaceWith("Add type arguments", loc, "{}[T.untyped, T.untyped]", typePrefixSym.show(gs));
            } else {
                e.replaceWith("Add type arguments", loc.copyEndWithZeroLength(), "[T.untyped, T.untyped]");
            }
        } else {
            auto numTypeArgs = klass.data(gs)->typeArity(gs);
            auto arg = ((klass == Symbols::Class() || klass == Symbols::T_Class()) ||
                        (klass == Symbols::Module() || klass == Symbols::T_Module()))
                           ? "T.anything"
                           : "T.untyped";
            vector<string> untypeds;
            for (int i = 0; i < numTypeArgs; i++) {
                untypeds.emplace_back(arg);
            }
            if (typePrefixSym.exists()) {
                e.replaceWith("Add type arguments", loc, "{}[{}]", typePrefixSym.show(gs),
                              absl::StrJoin(untypeds, ", "));
            } else {
                e.replaceWith("Add type arguments", loc.copyEndWithZeroLength(), "[{}]", absl::StrJoin(untypeds, ", "));
            }
        }
    }
}

void TypeErrorDiagnostics::explainUntyped(const GlobalState &gs, ErrorBuilder &e, ErrorClass what,
                                          const TypeAndOrigins &untyped, Loc originForUninitialized) {
    e.addErrorSection(untyped.explainGot(gs, originForUninitialized));

    if constexpr (sorbet::track_untyped_blame_mode || sorbet::debug_mode) {
        auto blameSymbol = untyped.type.untypedBlame();
        if (blameSymbol.exists()) {
            auto loc = blameSymbol.loc(gs);
            if (loc.exists()) {
                e.addErrorLine(loc, "Blames to `{}`, defined here", blameSymbol.show(gs));
            } else {
                e.addErrorNote("Blames to `{}`", blameSymbol.show(gs));
            }
        } else {
            e.addErrorNote("Blames to `{}`", "<none>");
        }
    }

    if (what == core::errors::Infer::UntypedValue) {
        e.addErrorNote("Support for `{}` is minimal. Consider using `{}` instead.", "typed: strong", "typed: strict");
    }
}

namespace {
optional<core::AutocorrectSuggestion::Edit> autocorrectEditForDSLMethod(const GlobalState &gs, Loc insertLoc,
                                                                        string_view prefix, ClassOrModuleRef dslOwner,
                                                                        string_view dsl, bool needsDslOwner) {
    if (needsDslOwner) {
        if (dsl == "") {
            return core::AutocorrectSuggestion::Edit{
                insertLoc,
                fmt::format("{}extend {}\n", prefix, dslOwner.show(gs)),
            };
        } else {
            return core::AutocorrectSuggestion::Edit{
                insertLoc,
                fmt::format("{}extend {}\n{}{}\n", prefix, dslOwner.show(gs), prefix, dsl),
            };
        }
    } else if (dsl != "") {
        return core::AutocorrectSuggestion::Edit{
            insertLoc,
            fmt::format("{}{}\n", prefix, dsl),
        };
    } else {
        return nullopt;
    }
}
} // namespace

namespace {
// Given a location, returns the insertion location (the start of the line after the line of the given location)
// and the correct indentation if you were to insert at the insertion location
// Useful for calculating the indentation of the next line after something like `class Foo`
optional<pair<Loc, int>> calculateIndentedNextLine(const GlobalState &gs, const Loc &loc) {
    auto [classStart, classEnd] = loc.toDetails(gs);

    auto [_, thisLinePadding] = loc.findStartOfIndentation(gs);

    core::Loc::Detail nextLineStart = {classStart.line + 1, 1};
    auto nextLineLoc = core::Loc::fromDetails(gs, loc.file(), nextLineStart, nextLineStart);
    if (!nextLineLoc.has_value()) {
        return nullopt;
    }
    auto [_nextLineIndented, nextLinePadding] = nextLineLoc.value().findStartOfIndentation(gs);

    return {{nextLineLoc.value(), max(thisLinePadding + 2, nextLinePadding)}};
}
} // namespace

// dslOwner can be noClassOrModule() to simply unconditionally insert the `dsl` string
// dsl can be `""` to simply insert `extend {dslOwner}` if dslOwner is not already an ancestor
optional<core::AutocorrectSuggestion::Edit>
TypeErrorDiagnostics::editForDSLMethod(const GlobalState &gs, FileRef fileToEdit, Loc defaultInsertLoc,
                                       ClassOrModuleRef inWhatRef, ClassOrModuleRef dslOwner, string_view dsl) {
    if (!inWhatRef.exists()) {
        // e.g., the DSL method was called on an instance, so there's no class to insert into
        return nullopt;
    }

    auto inWhat = inWhatRef.data(gs);
    auto inWhatSingleton = inWhat->lookupSingletonClass(gs);

    auto needsDslOwner = false;
    if (dslOwner.exists()) {
        needsDslOwner = !inWhatSingleton.data(gs)->derivesFrom(gs, dslOwner);
    }

    auto inCurrentFile = [&](const auto &loc) { return loc.file() == fileToEdit; };
    auto classLocs = inWhat->locs();
    auto classLoc = absl::c_find_if(classLocs, inCurrentFile);

    if (classLoc == classLocs.end()) {
        if ((inWhatRef == Symbols::root() || inWhatRef == Symbols::Object()) && defaultInsertLoc.exists()) {
            // We don't put any locs on <root> for performance (would have one loc for each file in the codebase)
            // If they're writing methods at the top level, it's probably a small script.
            // Just put the `extend` immediately above the sig.

            auto [thisLineIndented, thisLinePadding] = defaultInsertLoc.findStartOfIndentation(gs);
            auto thisLineStart = thisLineIndented.adjustLen(gs, -thisLinePadding, 0);
            string prefix(thisLinePadding, ' ');
            return autocorrectEditForDSLMethod(gs, thisLineStart, prefix, dslOwner, dsl, needsDslOwner);
        } else {
            return nullopt;
        }
    }

    auto nextLineRes = calculateIndentedNextLine(gs, *classLoc);
    if (!nextLineRes.has_value()) {
        return nullopt;
    }
    auto [insertLoc, padding] = nextLineRes.value();
    string prefix(padding, ' ');
    return autocorrectEditForDSLMethod(gs, insertLoc, prefix, dslOwner, dsl, needsDslOwner);
}

void TypeErrorDiagnostics::maybeInsertDSLMethod(const GlobalState &gs, ErrorBuilder &e, FileRef fileToEdit,
                                                Loc defaultInsertLoc, ClassOrModuleRef inWhatRef,
                                                ClassOrModuleRef dslOwner, string_view dsl) {
    auto edit = editForDSLMethod(gs, fileToEdit, defaultInsertLoc, inWhatRef, dslOwner, dsl);
    if (!edit.has_value()) {
        return;
    }

    auto label = dsl == "" ? fmt::format("Add `extend {}`", dslOwner.show(gs)) : fmt::format("Insert `{}`", dsl);

    e.addAutocorrect(core::AutocorrectSuggestion{move(label), {move(edit.value())}});
}

} // namespace sorbet::core
