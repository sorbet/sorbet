#include "environment.h"
#include "absl/strings/match.h"
#include "common/sort/sort.h"
#include "common/typecase.h"
#include "core/GlobalState.h"
#include "core/TypeConstraint.h"
#include "core/TypeErrorDiagnostics.h"
#include <algorithm> // find, remove_if

using namespace std;

namespace sorbet::infer {

namespace {
core::TypePtr dropConstructor(core::Context ctx, core::Loc loc, core::TypePtr tp) {
    if (auto mt = core::cast_type<core::MetaType>(tp)) {
        if (!mt->wrapped.isUntyped()) {
            if (auto e = ctx.state.beginError(loc, core::errors::Infer::BareTypeUsage)) {
                e.setHeader("Unsupported usage of bare type");
            }
        }
        return core::Types::untypedUntracked();
    }
    return tp;
}

bool typeTestReferencesVar(const InlinedVector<pair<cfg::LocalRef, core::TypePtr>, 1> &typeTest, cfg::LocalRef var) {
    return absl::c_any_of(typeTest, [var](auto &test) { return test.first == var; });
}

} // namespace

void TypeTestReverseIndex::addToIndex(cfg::LocalRef from, cfg::LocalRef to) {
    auto &list = index[from];
    // Maintain invariant: lists are sorted sets (no duplicate entries)
    // lower_bound returns the first location that is >= to's ID, which is where `to` should be inserted if *it != to
    // (uses binary search, O(log n))
    auto it = absl::c_lower_bound(list, to, [](const auto &a, const auto &b) -> bool { return a.id() < b.id(); });
    if (it == list.end() || *it != to) {
        list.insert(it, to);
    }
}

const InlinedVector<cfg::LocalRef, 1> &TypeTestReverseIndex::get(cfg::LocalRef from) const {
    auto it = index.find(from);
    if (it == index.end()) {
        return empty;
    }
    return it->second;
}

void TypeTestReverseIndex::replace(cfg::LocalRef from, InlinedVector<cfg::LocalRef, 1> &&list) {
    index[from] = std::move(list);
}

void TypeTestReverseIndex::cloneFrom(const TypeTestReverseIndex &index) {
    this->index = index.index;
}

const InlinedVector<cfg::LocalRef, 1> TypeTestReverseIndex::empty;

KnowledgeFilter::KnowledgeFilter(core::Context ctx, cfg::CFG &cfg) {
    used_vars.resize(cfg.numLocalVariables());
    for (auto &bb : cfg.basicBlocks) {
        ENFORCE(bb->bexit.cond.variable.exists());
        if (bb->bexit.cond.variable != cfg::LocalRef::unconditional() &&
            bb->bexit.cond.variable != cfg::LocalRef::blockCall()) {
            used_vars[bb->bexit.cond.variable.id()] = true;
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto &bb : cfg.forwardsTopoSort) {
            for (auto &bind : bb->exprs) {
                if (auto id = cfg::cast_instruction<cfg::Ident>(bind.value)) {
                    if (isNeeded(bind.bind.variable) && !isNeeded(id->what)) {
                        used_vars[id->what.id()] = true;
                        changed = true;
                    }
                } else if (auto send = cfg::cast_instruction<cfg::Send>(bind.value)) {
                    if (send->fun == core::Names::bang()) {
                        if (send->argRefs().empty()) {
                            if (isNeeded(bind.bind.variable) && !isNeeded(send->recv.variable)) {
                                used_vars[send->recv.variable.id()] = true;
                                changed = true;
                            }
                        }
                    } else if (send->fun == core::Names::eqeq()) {
                        if (send->argRefs().size() == 1) {
                            auto arg0 = send->argRefs()[0];
                            if (isNeeded(arg0) && !isNeeded(send->recv.variable)) {
                                used_vars[send->recv.variable.id()] = true;
                                changed = true;
                            } else if (isNeeded(send->recv.variable) && !isNeeded(arg0)) {
                                used_vars[arg0.id()] = true;
                                changed = true;
                            }
                        }
                    }
                }
            }
        }
    }
}

bool KnowledgeFilter::isNeeded(cfg::LocalRef var) {
    return used_vars[var.id()];
}

KnowledgeRef KnowledgeRef::under(core::Context ctx, const Environment &env, cfg::CFG &inWhat, cfg::BasicBlock *bb,
                                 bool isNeeded) const {
    if ((*this)->yesTypeTests.empty() && !isNeeded) {
        return *this;
    }
    KnowledgeRef copy = *this;
    if (env.isDead) {
        copy.markDead();
        return copy;
    }
    bool enteringLoop = bb->flags.isLoopHeader;
    for (auto &pair : env.vars()) {
        auto local = pair.first;
        auto &state = pair.second;
        if (enteringLoop && bb->outerLoops <= local.maxLoopWrite(inWhat)) {
            continue;
        }
        auto fnd = absl::c_find_if(copy->yesTypeTests, [&](auto const &e) -> bool { return e.first == local; });
        if (fnd == copy->yesTypeTests.end()) {
            // add info from env to knowledge
            ENFORCE(state.typeAndOrigins.type != nullptr);
            // This handles code snippets such as
            //
            //    if (...)
            //      v = true
            //      s = 1
            //    else
            //      v = false
            //      s = nil
            //    end
            //
            //    if (v)
            //      puts(s + 1)
            //    end
            //
            // This pattern is relatively rare in user code, but it ends up
            // being important inside the desugaring of `||` and `&&` as well as
            // in inferring results from a `hard_assert`
            //
            // Adding this information makes environments much larger than they
            // would be otherwise; Many of the performance optimizations in this
            // file effectively exist to support this feature.

            auto &type = state.typeAndOrigins.type;
            if (isNeeded && !type.isUntyped() && !core::isa_type<core::MetaType>(type)) {
                // Direct mutation of `yesTypeTests` rather than going through `addYesTypeTest`.
                // This is fine since `copy` is unmoored from a particular environment.
                copy.mutate().yesTypeTests.emplace_back(local, type);
            }
        } else {
            auto &second = fnd->second;
            auto &typeAndOrigin = state.typeAndOrigins;
            auto combinedType = core::Types::all(ctx, typeAndOrigin.type, second);
            if (combinedType.isBottom()) {
                copy.markDead();
                break;
            }
        }
    }
    return copy;
}

void KnowledgeFact::min(core::Context ctx, const KnowledgeFact &other) {
    for (auto it = yesTypeTests.begin(); it != yesTypeTests.end(); /* nothing */) {
        auto &entry = *it;
        cfg::LocalRef local = entry.first;
        auto fnd = absl::c_find_if(other.yesTypeTests, [&](auto const &elem) -> bool { return elem.first == local; });
        if (fnd == other.yesTypeTests.end()) {
            // Note: No need to update Environment::typeTestsWithVar since it is an overapproximation
            it = yesTypeTests.erase(it);
        } else {
            entry.second = core::Types::any(ctx, fnd->second, entry.second);
            it++;
        }
    }
    for (auto it = noTypeTests.begin(); it != noTypeTests.end(); /* nothing */) {
        auto &entry = *it;
        cfg::LocalRef local = entry.first;
        auto fnd = absl::c_find_if(other.noTypeTests, [&](auto const &elem) -> bool { return elem.first == local; });
        if (fnd == other.noTypeTests.end()) {
            // Note: No need to update Environment::typeTestsWithVar since it is an overapproximation
            it = noTypeTests.erase(it);
        } else {
            entry.second = core::Types::all(ctx, fnd->second, entry.second);
            it++;
        }
    }
}

void KnowledgeFact::sanityCheck() const {
    if constexpr (!debug_mode) {
        return;
    }
    for (auto &a : yesTypeTests) {
        ENFORCE(a.second != nullptr);
        ENFORCE(!a.second.isUntyped());
    }
    for (auto &a : noTypeTests) {
        ENFORCE(a.second != nullptr);
        ENFORCE(!a.second.isUntyped());
    }
}

string KnowledgeFact::toString(const core::GlobalState &gs, const cfg::CFG &cfg) const {
    vector<string> buf1, buf2;

    for (auto &el : yesTypeTests) {
        buf1.emplace_back(
            fmt::format("    {} to be {}\n", el.first.showRaw(gs, cfg), el.second.toStringWithTabs(gs, 0)));
    }
    for (auto &el : noTypeTests) {
        buf2.emplace_back(
            fmt::format("    {} NOT to be {}\n", el.first.showRaw(gs, cfg), el.second.toStringWithTabs(gs, 0)));
    }
    fast_sort(buf1);
    fast_sort(buf2);

    return fmt::format("{}{}", fmt::join(buf1, ""), fmt::join(buf2, ""));
}

namespace {
// Shared, immutable stand-in for "no knowledge". It is never refcounted: a null `KnowledgeRef::knowledge`
// means empty, and `mutate()` allocates a real `KnowledgeFact` on first write.
const KnowledgeFact &emptyKnowledgeFact() {
    static const KnowledgeFact empty;
    return empty;
}
} // namespace

// Default-constructed knowledge is empty and does not allocate. Every variable in every basic block's
// Environment carries two of these, so allocating eagerly here was the largest source of allocation
// churn during inference.
KnowledgeRef::KnowledgeRef() = default;

const KnowledgeFact &KnowledgeRef::operator*() const {
    return knowledge ? *knowledge.get() : emptyKnowledgeFact();
}

const KnowledgeFact *KnowledgeRef::operator->() const {
    return knowledge ? knowledge.get() : &emptyKnowledgeFact();
}

KnowledgeFact::KnowledgeFact(bool isDead, const InlinedVector<std::pair<cfg::LocalRef, core::TypePtr>, 1> &yesTypeTests,
                             const InlinedVector<std::pair<cfg::LocalRef, core::TypePtr>, 1> &noTypeTests)
    : isDead(isDead), yesTypeTests(yesTypeTests), noTypeTests(noTypeTests) {}

core::RefPtr<KnowledgeFact> KnowledgeFact::freshCopy() {
    return core::makeRefPtr<KnowledgeFact>(isDead, yesTypeTests, noTypeTests);
}

KnowledgeFact &KnowledgeRef::mutate() {
    if (!knowledge) {
        knowledge = core::makeRefPtr<KnowledgeFact>();
    } else if (knowledge->hasMultipleRefs()) {
        knowledge = knowledge->freshCopy();
    }
    ENFORCE(!knowledge->hasMultipleRefs());
    return *knowledge.get();
}

void KnowledgeRef::addYesTypeTest(cfg::LocalRef of, TypeTestReverseIndex &index, cfg::LocalRef ref,
                                  core::TypePtr type) {
    index.addToIndex(ref, of);
    this->mutate().yesTypeTests.emplace_back(ref, move(type));
}

void KnowledgeRef::addNoTypeTest(cfg::LocalRef of, TypeTestReverseIndex &index, cfg::LocalRef ref, core::TypePtr type) {
    index.addToIndex(ref, of);
    this->mutate().noTypeTests.emplace_back(ref, move(type));
}

void KnowledgeRef::markDead() {
    this->mutate().isDead = true;
}

void KnowledgeRef::min(core::Context ctx, const KnowledgeFact &other) {
    this->mutate().min(ctx, other);
}

void KnowledgeRef::removeReferencesToVar(cfg::LocalRef var) {
    if (typeTestReferencesVar((*this)->yesTypeTests, var) || typeTestReferencesVar((*this)->noTypeTests, var)) {
        auto &typeTests = this->mutate();
        // No requirement to update Environment::typeTestsWithVar, which is an overapproximation.
        typeTests.yesTypeTests.erase(remove_if(typeTests.yesTypeTests.begin(), typeTests.yesTypeTests.end(),
                                               [&](auto const &c) -> bool { return c.first == var; }),
                                     typeTests.yesTypeTests.end());
        typeTests.noTypeTests.erase(remove_if(typeTests.noTypeTests.begin(), typeTests.noTypeTests.end(),
                                              [&](auto const &c) -> bool { return c.first == var; }),
                                    typeTests.noTypeTests.end());
    }
}

string TestedKnowledge::toString(const core::GlobalState &gs, const cfg::CFG &cfg) const {
    fmt::memory_buffer buf;
    if (!_truthy->noTypeTests.empty() || !_truthy->yesTypeTests.empty()) {
        fmt::format_to(std::back_inserter(buf), "  Being truthy entails:\n{}", _truthy->toString(gs, cfg));
    }
    if (!_falsy->noTypeTests.empty() || !_falsy->yesTypeTests.empty()) {
        fmt::format_to(std::back_inserter(buf), "  Being falsy entails:\n{}", _falsy->toString(gs, cfg));
    }
    return to_string(buf);
}

void TestedKnowledge::replaceTruthy(cfg::LocalRef of, TypeTestReverseIndex &index, const KnowledgeRef &newTruthy) {
    // Note: No need to remove old items from Environment::typeTestsWithVar since it is an overapproximation
    for (auto &entry : newTruthy->yesTypeTests) {
        index.addToIndex(entry.first, of);
    }

    for (auto &entry : newTruthy->noTypeTests) {
        index.addToIndex(entry.first, of);
    }

    _truthy = newTruthy;
}

void TestedKnowledge::replaceFalsy(cfg::LocalRef of, TypeTestReverseIndex &index, const KnowledgeRef &newFalsy) {
    // Note: No need to remove old items from Environment::typeTestsWithVar since it is an overapproximation
    for (auto &entry : newFalsy->yesTypeTests) {
        index.addToIndex(entry.first, of);
    }

    for (auto &entry : newFalsy->noTypeTests) {
        index.addToIndex(entry.first, of);
    }

    _falsy = newFalsy;
}

void TestedKnowledge::replace(cfg::LocalRef of, TypeTestReverseIndex &index, const TestedKnowledge &knowledge) {
    this->seenTruthyOption = knowledge.seenTruthyOption;
    this->seenFalsyOption = knowledge.seenFalsyOption;
    replaceFalsy(of, index, knowledge.falsy());
    replaceTruthy(of, index, knowledge.truthy());
}

void TestedKnowledge::removeReferencesToVar(cfg::LocalRef var) {
    this->_truthy.removeReferencesToVar(var);
    this->_falsy.removeReferencesToVar(var);
}

void TestedKnowledge::emitKnowledgeSizeMetric() const {
    // Counting these turns out to be rather slow for tests; if you're curious to
    // see the numbers, you can uncomment these and recompile.
    // histogramInc("infer.knowledge.truthy.yes.size", _truthy->yesTypeTests.size());
    // histogramInc("infer.knowledge.truthy.no.size", _truthy->noTypeTests.size());
    // histogramInc("infer.knowledge.falsy.yes.size", _falsy->yesTypeTests.size());
    // histogramInc("infer.knowledge.falsy.no.size", _falsy->noTypeTests.size());
}

void TestedKnowledge::sanityCheck() const {
    if constexpr (!debug_mode) {
        return;
    }
    _truthy->sanityCheck();
    _falsy->sanityCheck();
    ENFORCE(TestedKnowledge::empty._falsy->yesTypeTests.empty());
    ENFORCE(TestedKnowledge::empty._falsy->noTypeTests.empty());
    ENFORCE(TestedKnowledge::empty._truthy->noTypeTests.empty());
    ENFORCE(TestedKnowledge::empty._truthy->yesTypeTests.empty());
}

string Environment::toString(const core::GlobalState &gs, const cfg::CFG &cfg) const {
    fmt::memory_buffer buf;
    if (isDead) {
        fmt::format_to(std::back_inserter(buf), "dead={:d}\n", isDead);
    }
    vector<pair<cfg::LocalRef, VariableState>> sorted;
    for (const auto &pair : _vars) {
        sorted.emplace_back(pair);
    }
    fast_sort(sorted, [&cfg](const auto &lhs, const auto &rhs) -> bool {
        return lhs.first.data(cfg)._name.rawId() < rhs.first.data(cfg)._name.rawId() ||
               (lhs.first.data(cfg)._name.rawId() == rhs.first.data(cfg)._name.rawId() &&
                lhs.first.data(cfg).unique < rhs.first.data(cfg).unique);
    });
    for (const auto &pair : sorted) {
        auto var = pair.first;
        auto &state = pair.second;
        if (var.data(cfg)._name == core::Names::debugEnvironmentTemp()) {
            continue;
        }
        fmt::format_to(std::back_inserter(buf), "{}: {}{}\n{}\n", var.showRaw(gs, cfg),
                       state.typeAndOrigins.type.toStringWithTabs(gs, 0), state.knownTruthy ? " (and truthy)\n" : "",
                       state.knowledge.toString(gs, cfg));
    }
    return to_string(buf);
}

bool Environment::hasType(core::Context ctx, cfg::LocalRef symbol) const {
    auto fnd = _vars.find(symbol);
    if (fnd == _vars.end()) {
        return false;
    }
    // We don't distinguish between nullptr and "not set"
    return fnd->second.typeAndOrigins.type != nullptr;
}

Environment::VariableInfo Environment::getRefInfo(cfg::LocalRef symbol) const {
    auto fnd = _vars.find(symbol);
    if (fnd == _vars.end()) {
        return VariableInfo{
            uninitialized,
            TestedKnowledge::empty,
            false,
            false,
        };
    }

    return VariableInfo{
        fnd->second.typeAndOrigins,
        fnd->second.knowledge,
        fnd->second.knownTruthy,
        true,
    };
}

const core::TypeAndOrigins &Environment::getTypeAndOrigin(cfg::LocalRef symbol) const {
    auto info = getRefInfo(symbol);

    if (info.wasFound) {
        ENFORCE(info.typeAndOrigins.type != nullptr);
    }

    return info.typeAndOrigins;
}

const core::TypeAndOrigins &Environment::getAndFillTypeAndOrigin(cfg::LocalRef symbol, core::TypePtr &ty) const {
    const auto &ret = getTypeAndOrigin(symbol);
    ty = ret.type;
    return ret;
}

const core::TypeAndOrigins &Environment::getAndFillTypeAndOrigin(cfg::VariableUseSite &symbol) const {
    return getAndFillTypeAndOrigin(symbol.variable, symbol.type);
}

bool Environment::getKnownTruthy(cfg::LocalRef var) const {
    return getRefInfo(var).knownTruthy;
}

void Environment::propagateKnowledge(core::Context ctx, cfg::LocalRef to, cfg::LocalRef from,
                                     KnowledgeFilter &knowledgeFilter) {
    if (knowledgeFilter.isNeeded(to) && knowledgeFilter.isNeeded(from)) {
        auto &fromState = _vars[from];
        auto &toState = _vars[to];
        toState.knownTruthy = fromState.knownTruthy;
        auto &toKnowledge = toState.knowledge;
        auto &fromKnowledge = fromState.knowledge;
        if (fromState.typeAndOrigins.type == nullptr) {
            fromState.typeAndOrigins.type = core::Types::nilClass();
        }
        if (toState.typeAndOrigins.type == nullptr) {
            toState.typeAndOrigins.type = core::Types::nilClass();
        }

        // Copy properties from fromKnowledge to toKnowledge
        toKnowledge.replace(to, typeTestsWithVar, fromKnowledge);

        toKnowledge.truthy().addNoTypeTest(to, typeTestsWithVar, from, core::Types::falsyTypes());
        toKnowledge.falsy().addYesTypeTest(to, typeTestsWithVar, from, core::Types::falsyTypes());
        fromKnowledge.truthy().addNoTypeTest(from, typeTestsWithVar, to, core::Types::falsyTypes());
        fromKnowledge.falsy().addYesTypeTest(from, typeTestsWithVar, to, core::Types::falsyTypes());
        fromKnowledge.sanityCheck();
        toKnowledge.sanityCheck();
    }
}

void Environment::clearKnowledge(core::Context ctx, cfg::LocalRef reassigned, KnowledgeFilter &knowledgeFilter) {
    auto &typesWithReassigned = typeTestsWithVar.get(reassigned);
    if (!typesWithReassigned.empty()) {
        InlinedVector<cfg::LocalRef, 1> replacement;
        for (auto &var : typesWithReassigned) {
            if (knowledgeFilter.isNeeded(var)) {
                auto &k = getKnowledge(var);
                k.removeReferencesToVar(reassigned);
                k.sanityCheck();
            } else {
                replacement.emplace_back(var);
            }
        }
        typeTestsWithVar.replace(reassigned, std::move(replacement));
    }

    auto fnd = _vars.find(reassigned);
    ENFORCE(fnd != _vars.end());
    fnd->second.knownTruthy = false;
}

namespace {

// A singleton is a class which is inhabited by a single value.
//
// If a variable != a value whose type is a singleton, then that variable's type must not be that value's type.
//
// This is not the case for most other equality tests. e.g., x != 0 does not imply ¬ x : Integer.
//
// This powers (among other things) exhaustiveness checking for T::Enum.
bool isSingleton(core::Context ctx, const core::TypePtr &ty, bool includeSingletonClasses) {
    auto sym = core::Symbols::noClassOrModule();
    if (core::isa_type<core::ClassType>(ty)) {
        auto c = core::cast_type_nonnull<core::ClassType>(ty);
        sym = c.symbol;
    } else if (core::isa_type<core::AppliedType>(ty)) {
        auto &a = core::cast_type_nonnull<core::AppliedType>(ty);
        sym = a.klass;
    }

    if (!sym.exists()) {
        return false;
    }

    // Singletons that are built into the Ruby VM
    if (sym == core::Symbols::NilClass() || sym == core::Symbols::FalseClass() || sym == core::Symbols::TrueClass()) {
        return true;
    }

    auto data = sym.data(ctx);

    // T::Enum values are modeled as singletons of their own fake class.
    if (data->name.isTEnumName(ctx)) {
        return true;
    }

    // attachedClass on untyped symbol is defined to return itself
    if (includeSingletonClasses && sym != core::Symbols::untyped()) {
        // Check for Ruby singleton class objects
        auto attachedClass = data->attachedClass(ctx);
        if (attachedClass.exists() && (data->flags.isFinal || attachedClass.data(ctx)->flags.isModule)) {
            // module singleton classes are final even if not declared `final!` because of how the Ruby VM works
            return true;
        }
    }

    // The Ruby stdlib has a Singleton module which lets people invent their own singletons.
    return (data->derivesFrom(ctx, core::Symbols::Singleton()) && data->flags.isFinal);
}

} // namespace

void Environment::updateKnowledgeKindOf(core::Context ctx, cfg::LocalRef local, core::Loc loc,
                                        const core::TypePtr &klassType, cfg::LocalRef ref,
                                        KnowledgeFilter &knowledgeFilter, core::NameRef fun) {
    auto &whoKnows = getKnowledge(local);

    core::ClassOrModuleRef klass = core::Types::getRepresentedClass(ctx, klassType);
    if (klass.exists()) {
        auto ty = klass.data(ctx)->externalType();
        if (!ty.isUntyped()) {
            whoKnows.truthy().addYesTypeTest(local, typeTestsWithVar, ref, ty);
            if (fun != core::Names::instanceOf_p() || klass.data(ctx)->flags.isFinal) {
                // x.instance_of(y) checks wether `x`'s class is directly equal to `y`
                // If the expression is false, we can't addNoTypeTest unless we know there are no subclasses.
                whoKnows.falsy().addNoTypeTest(local, typeTestsWithVar, ref, ty);
            }
        }
    } else if (auto klassTypeApp = core::cast_type<core::AppliedType>(klassType)) {
        if (klassTypeApp->klass == core::Symbols::Class() || klassTypeApp->klass == core::Symbols::Module()) {
            auto currentAlignment =
                core::Types::alignBaseTypeArgs(ctx, klassTypeApp->klass, klassTypeApp->targs, core::Symbols::Module());
            auto it = absl::c_find_if(currentAlignment, [&](auto tmRef) {
                return tmRef.data(ctx)->name == core::Names::Constants::AttachedClass();
            });
            ENFORCE(it != currentAlignment.end());
            auto instanceTy = klassTypeApp->targs[distance(currentAlignment.begin(), it)];
            if (!instanceTy.isUntyped()) {
                whoKnows.truthy().addYesTypeTest(local, typeTestsWithVar, ref, instanceTy);
                // Omitting falsy().addNoTypeTest because #4358 is even more prevalent with `T::Class`/`T::Module` types
                // https://github.com/sorbet/sorbet/issues/4358
            }
        }
    } else if (core::isa_type<core::SelfTypeParam>(klassType)) {
        auto selfTypeParam = core::cast_type_nonnull<core::SelfTypeParam>(klassType);
        if (const auto lambdaParam = core::cast_type<core::LambdaParam>(selfTypeParam.definition.resultType(ctx))) {
            return updateKnowledgeKindOf(ctx, local, loc, lambdaParam->upperBound, ref, knowledgeFilter, fun);
        }
    }
}

void Environment::updateKnowledge(core::Context ctx, cfg::LocalRef local, core::Loc loc, const cfg::Send *send,
                                  KnowledgeFilter &knowledgeFilter) {
    if (!send->fun.isUpdateKnowledgeName()) {
        // We short circuit here (1) for an honestly negligible performance improvement, but
        // importantly (2) so that if a new method is added to this method, you'll be forced to add it
        // to the above list, as that list of names is special more than just inside this method.
        return;
    }

    if (!knowledgeFilter.isNeeded(local)) {
        return;
    }

    auto &whoKnows = getKnowledge(local);

    if (send->fun == core::Names::bang()) {
        auto fnd = _vars.find(send->recv.variable);
        if (fnd != _vars.end()) {
            whoKnows.replaceTruthy(local, typeTestsWithVar, fnd->second.knowledge.falsy());
            whoKnows.replaceFalsy(local, typeTestsWithVar, fnd->second.knowledge.truthy());
            fnd->second.knowledge.truthy().addYesTypeTest(fnd->first, typeTestsWithVar, local,
                                                          core::Types::falsyTypes());
            fnd->second.knowledge.falsy().addNoTypeTest(fnd->first, typeTestsWithVar, local, core::Types::falsyTypes());
        }
        whoKnows.truthy().addYesTypeTest(local, typeTestsWithVar, send->recv.variable, core::Types::falsyTypes());
        whoKnows.falsy().addNoTypeTest(local, typeTestsWithVar, send->recv.variable, core::Types::falsyTypes());

        whoKnows.sanityCheck();
        return;
    }

    if (send->fun == core::Names::nil_p()) {
        whoKnows.truthy().addYesTypeTest(local, typeTestsWithVar, send->recv.variable, core::Types::nilClass());
        whoKnows.falsy().addNoTypeTest(local, typeTestsWithVar, send->recv.variable, core::Types::nilClass());
        whoKnows.sanityCheck();
        return;
    }

    if (send->fun == core::Names::blank_p()) {
        // Note that this assumes that .blank? is a rails-compatible monkey patch.
        // In other cases this flow analysis might make incorrect assumptions.
        whoKnows.falsy().addNoTypeTest(local, typeTestsWithVar, send->recv.variable, core::Types::falsyTypes());
        whoKnows.sanityCheck();
        return;
    }

    if (send->fun == core::Names::present_p()) {
        // Note that this assumes that .present? is a rails-compatible monkey patch.
        // In other cases this flow analysis might make incorrect assumptions.
        whoKnows.truthy().addNoTypeTest(local, typeTestsWithVar, send->recv.variable, core::Types::falsyTypes());
        whoKnows.sanityCheck();
        return;
    }

    if (send->argRefs().empty()) {
        return;
    }

    if (send->fun == core::Names::kindOf_p() || send->fun == core::Names::isA_p() ||
        send->fun == core::Names::instanceOf_p()) {
        const auto &klassType = send->argTypes()[0];
        auto ref = send->recv.variable;
        updateKnowledgeKindOf(ctx, local, loc, klassType, ref, knowledgeFilter, send->fun);
        whoKnows.sanityCheck();
        return;
    }

    if (send->fun == core::Names::eqeq() || send->fun == core::Names::equal_p() || send->fun == core::Names::neq()) {
        const auto &argType = send->argTypes()[0];
        const auto &recvType = send->recv.type;

        auto funIsEq = send->fun == core::Names::eqeq() || send->fun == core::Names::equal_p();
        auto &truthy = funIsEq ? whoKnows.truthy() : whoKnows.falsy();
        auto &falsy = funIsEq ? whoKnows.falsy() : whoKnows.truthy();

        ENFORCE(argType != nullptr);
        ENFORCE(recvType != nullptr);
        auto includeSingletonClasses = true;
        if (!argType.isUntyped()) {
            truthy.addYesTypeTest(local, typeTestsWithVar, send->recv.variable, argType);
            if (isSingleton(ctx, argType, includeSingletonClasses)) {
                falsy.addNoTypeTest(local, typeTestsWithVar, send->recv.variable, argType);
            }
        }

        if (!recvType.isUntyped()) {
            auto arg0 = send->argRefs()[0];
            truthy.addYesTypeTest(local, typeTestsWithVar, arg0, recvType);
            if (isSingleton(ctx, recvType, includeSingletonClasses)) {
                falsy.addNoTypeTest(local, typeTestsWithVar, arg0, recvType);
            }
        }

        whoKnows.sanityCheck();
        return;
    }

    if (send->fun == core::Names::tripleEq()) {
        const auto &klassType = send->recv.type;
        const auto ref = send->argRefs()[0];
        // `when` against class literal
        updateKnowledgeKindOf(ctx, local, loc, klassType, ref, knowledgeFilter, send->fun);

        // `when` against singleton
        // check if s is a singleton. in this case we can learn that
        // a failed comparison means that type test would also fail.
        //
        // Have to exclude singleton classes, because this logic only applies for non-`Module`
        // types, where `===` is `Kernel#===` (and is the same as `Kernel#==`).
        //
        // In other words, this half of the `===` logic behaves more like the `==` case in
        // `updateKnowledge`, excluding Module objects.
        auto includeSingletonClasses = false;
        if (isSingleton(ctx, klassType, includeSingletonClasses)) {
            whoKnows.truthy().addYesTypeTest(local, typeTestsWithVar, ref, klassType);
            whoKnows.falsy().addNoTypeTest(local, typeTestsWithVar, ref, klassType);
        }

        // `when` against a literal
        if (core::isa_type<core::NamedLiteralType>(klassType) || core::isa_type<core::IntegerLiteralType>(klassType) ||
            core::isa_type<core::FloatLiteralType>(klassType)) {
            whoKnows.truthy().addYesTypeTest(local, typeTestsWithVar, ref, klassType);
        }
        whoKnows.sanityCheck();
        return;
    }

    if (send->fun == core::Names::lessThan() || send->fun == core::Names::leq()) {
        auto argType = send->argTypes()[0];
        if (argType.isUntyped() ||
            (!core::isa_type<core::ClassType>(argType) && !core::isa_type<core::AppliedType>(argType))) {
            return;
        }

        const auto &recvType = send->recv.type;
        if (!recvType.derivesFrom(ctx, core::Symbols::Module())) {
            return;
        }

        auto argSym = core::Types::getRepresentedClass(ctx, argType);
        if (!argSym.exists()) {
            return;
        }

        // We only know the NoTypeTest for `<=`, not `<`, because `x < A` being false could mean
        // that `x == A`, which would mean `x` still has type `T.class_of(A)`.
        bool canAddNoTypeTest = send->fun == core::Names::leq();

        const auto &argSymData = argSym.data(ctx);
        if (argSymData->isModule()) {
            argType = core::Types::tModule(argSymData->externalType());

            // Can't add noTypeTest for module types, because approximateSubtract would drop the
            // subtypes of `::Class` from the type, not just our `T::Class[argSymModule]` type.
            // That is, approximateSubtract isn't very sophisticated in the AppliedType case:
            // https://github.com/sorbet/sorbet/issues/9397
            canAddNoTypeTest = false;
        }

        whoKnows.truthy().addYesTypeTest(local, typeTestsWithVar, send->recv.variable, argType);
        if (canAddNoTypeTest) {
            whoKnows.falsy().addNoTypeTest(local, typeTestsWithVar, send->recv.variable, argType);
        }
        whoKnows.sanityCheck();
        return;
    }

    if (send->fun == core::Names::checkMatchArray()) {
        auto tupleType = core::cast_type<core::TupleType>(send->argTypes()[1]);
        if (tupleType == nullptr) {
            return;
        }

        auto typeTestType = core::Types::bottom();
        for (const auto &klassType : tupleType->elems) {
            // This mimics the non-T::Class case in `updateKnowledgeKindOf`
            // We could extend this to `T::Class` types in the future, but let's start simple.
            auto klass = core::Types::getRepresentedClass(ctx, klassType);
            if (klass.exists()) {
                auto ty = klass.data(ctx)->externalType();
                if (ty.isUntyped()) {
                    return;
                }

                typeTestType = core::Types::any(ctx, move(typeTestType), move(ty));
            } else if (isSingleton(ctx, klassType, /* includeSingletonClasses */ false)) {
                typeTestType = core::Types::any(ctx, move(typeTestType), klassType);
            } else {
                return;
            }
        }

        auto ref = send->argRefs()[0];
        whoKnows.truthy().addYesTypeTest(local, typeTestsWithVar, ref, typeTestType);
        whoKnows.falsy().addNoTypeTest(local, typeTestsWithVar, ref, typeTestType);

        whoKnows.sanityCheck();
        return;
    }
}

void Environment::setTypeAndOrigin(cfg::LocalRef symbol, const core::TypeAndOrigins &typeAndOrigins) {
    ENFORCE(typeAndOrigins.type != nullptr);
    _vars[symbol].typeAndOrigins = typeAndOrigins;
}

const Environment &Environment::withCond(core::Context ctx, const Environment &env, Environment &copy, bool isTrue,
                                         const UnorderedMap<cfg::LocalRef, VariableState> &filter) {
    ENFORCE(env.bb->bexit.cond.variable.exists());
    if (env.bb->bexit.cond.variable == cfg::LocalRef::unconditional() ||
        env.bb->bexit.cond.variable == cfg::LocalRef::blockCall()) {
        return env;
    }
    copy.cloneFrom(env);
    copy.assumeKnowledge(ctx, isTrue, env.bb->bexit.cond.variable, ctx.locAt(env.bb->bexit.loc), filter);
    return copy;
}

void Environment::assumeKnowledge(core::Context ctx, bool isTrue, cfg::LocalRef cond, core::Loc loc,
                                  const UnorderedMap<cfg::LocalRef, VariableState> &filter) {
    const auto &thisKnowledge = getKnowledge(cond, false);
    thisKnowledge.sanityCheck();
    if (!isTrue) {
        if (getKnownTruthy(cond)) {
            isDead = true;
            return;
        }

        core::TypeAndOrigins tp = getTypeAndOrigin(cond);
        tp.origins.emplace_back(loc);
        if (tp.type.isUntyped()) {
            tp.type = core::Types::falsyTypes();
        } else {
            tp.type = core::Types::all(ctx, tp.type, core::Types::falsyTypes());
            if (tp.type.isBottom()) {
                isDead = true;
                return;
            }
        }
        setTypeAndOrigin(cond, tp);
    } else {
        core::TypeAndOrigins tp = getTypeAndOrigin(cond);
        tp.origins.emplace_back(loc);
        tp.type = core::Types::dropSubtypesOf(ctx, tp.type, core::Types::falsySymbols());
        if (tp.type.isBottom()) {
            isDead = true;
            return;
        }
        setTypeAndOrigin(cond, tp);
        _vars[cond].knownTruthy = true;
    }

    if (isDead) {
        return;
    }

    auto &knowledgeToChoose = isTrue ? thisKnowledge.truthy() : thisKnowledge.falsy();
    auto &yesTests = knowledgeToChoose->yesTypeTests;
    auto &noTests = knowledgeToChoose->noTypeTests;

    for (auto &typeTested : yesTests) {
        if (!filter.contains(typeTested.first)) {
            continue;
        }
        core::TypeAndOrigins tp = getTypeAndOrigin(typeTested.first);
        auto glbbed = core::Types::all(ctx, tp.type, typeTested.second);
        if (tp.type != glbbed) {
            tp.origins.emplace_back(loc);
            tp.type = std::move(glbbed);
        }
        setTypeAndOrigin(typeTested.first, tp);
        if (tp.type.isBottom()) {
            isDead = true;
            return;
        }
    }

    for (auto &typeTested : noTests) {
        if (!filter.contains(typeTested.first)) {
            continue;
        }
        core::TypeAndOrigins tp = getTypeAndOrigin(typeTested.first);
        tp.origins.emplace_back(loc);

        if (!tp.type.isUntyped()) {
            tp.type = core::Types::approximateSubtract(ctx, tp.type, typeTested.second);
            setTypeAndOrigin(typeTested.first, tp);
            if (tp.type.isBottom()) {
                isDead = true;
                return;
            }
        }
    }
}

void Environment::mergeWith(core::Context ctx, const Environment &other, cfg::CFG &inWhat, cfg::BasicBlock *bb,
                            KnowledgeFilter &knowledgeFilter) {
    this->isDead |= other.isDead;
    for (auto &pair : _vars) {
        auto var = pair.first;
        const auto &otherInfo = other.getRefInfo(var);
        const auto &otherTO = otherInfo.typeAndOrigins;
        auto &thisTO = pair.second.typeAndOrigins;
        if (thisTO.type != nullptr) {
            thisTO.type = core::Types::any(ctx, thisTO.type, otherTO.type);
            thisTO.type.sanityCheck(ctx);
            for (auto origin : otherTO.origins) {
                if (!absl::c_linear_search(thisTO.origins, origin)) {
                    thisTO.origins.emplace_back(origin);
                }
            }
            pair.second.knownTruthy = pair.second.knownTruthy && otherInfo.knownTruthy;
        } else {
            thisTO = otherTO;
            pair.second.knownTruthy = otherInfo.knownTruthy;
        }

        if (bb->flags.isLoopHeader && bb->outerLoops <= var.maxLoopWrite(inWhat)) {
            continue;
        }
        bool canBeFalsy = core::Types::canBeFalsy(ctx, otherTO.type) && !otherInfo.knownTruthy;
        bool canBeTruthy = core::Types::canBeTruthy(ctx, otherTO.type);

        if (canBeTruthy) {
            auto &thisKnowledge = pair.second.knowledge;
            auto otherTruthy =
                otherInfo.knowledge.truthy().under(ctx, other, inWhat, bb, knowledgeFilter.isNeeded(var));
            if (!otherTruthy->isDead) {
                if (!thisKnowledge.seenTruthyOption) {
                    thisKnowledge.seenTruthyOption = true;
                    thisKnowledge.replaceTruthy(var, typeTestsWithVar, otherTruthy);
                } else {
                    thisKnowledge.truthy().min(ctx, *otherTruthy);
                }
            }
        }

        if (canBeFalsy) {
            auto &thisKnowledge = pair.second.knowledge;
            auto otherFalsy = otherInfo.knowledge.falsy().under(ctx, other, inWhat, bb, knowledgeFilter.isNeeded(var));
            if (!otherFalsy->isDead) {
                if (!thisKnowledge.seenFalsyOption) {
                    thisKnowledge.seenFalsyOption = true;
                    thisKnowledge.replaceFalsy(var, typeTestsWithVar, otherFalsy);
                } else {
                    thisKnowledge.falsy().min(ctx, *otherFalsy);
                }
            }
        }
    }
}

void Environment::computePins(core::Context ctx, const vector<Environment> &envs, const cfg::CFG &inWhat,
                              const cfg::BasicBlock *bb) {
    if (bb->backEdges.empty()) {
        return;
    }

    for (auto &pair : _vars) {
        auto var = pair.first;
        core::TypeAndOrigins tp;

        auto bindMinLoops = var.minLoops(inWhat);
        if (bindMinLoops.pin == cfg::MinLoops::Pin::None &&
            (bb->outerLoops == bindMinLoops.level || bindMinLoops.level == var.maxLoopWrite(inWhat))) {
            continue;
        }

        for (cfg::BasicBlock *parent : bb->backEdges) {
            auto &other = envs[parent->id];
            auto otherPin = other.pinnedTypes.find(var);
            if (otherPin == other.pinnedTypes.end()) {
                continue;
            }

            if (tp.type != nullptr) {
                tp.type = core::Types::any(ctx, tp.type, otherPin->second.type);
                for (auto origin : otherPin->second.origins) {
                    if (!absl::c_linear_search(tp.origins, origin)) {
                        tp.origins.emplace_back(origin);
                    }
                }
                tp.type.sanityCheck(ctx);
            } else {
                tp = otherPin->second;
            }
        }

        if (tp.type != nullptr) {
            pinnedTypes[var] = tp;
        }
    }
}

void Environment::populateFrom(core::Context ctx, const Environment &other) {
    this->isDead = other.isDead;
    for (auto &pair : _vars) {
        auto var = pair.first;
        auto info = other.getRefInfo(var);
        pair.second.typeAndOrigins = info.typeAndOrigins;
        pair.second.knowledge.replace(var, typeTestsWithVar, info.knowledge);
        pair.second.knownTruthy = info.knownTruthy;
    }

    this->pinnedTypes = other.pinnedTypes;
}

core::TypePtr flatmapHack(core::Context ctx, const core::TypePtr &receiver, const core::TypePtr &returnType,
                          core::NameRef fun, const core::Loc &loc, const core::NameRef currentMethodName) {
    if (fun != core::Names::flatMap()) {
        return returnType;
    }
    if (!receiver.derivesFrom(ctx, core::Symbols::Enumerable())) {
        return returnType;
    }

    if (!receiver.isUntyped() && (receiver.derivesFrom(ctx, core::Symbols::Enumerator_Lazy()) ||
                                  receiver.derivesFrom(ctx, core::Symbols::Enumerator_Chain()))

    ) {
        return returnType;
    }

    int64_t flattenDepth = 1;
    auto mapType = core::Types::arrayOf(ctx, returnType);

    const core::TypeAndOrigins recvType{mapType, loc};
    core::TypeAndOrigins arg{core::make_type<core::IntegerLiteralType>((int64_t)flattenDepth), recvType.origins};
    InlinedVector<const core::TypeAndOrigins *, 2> args{&arg};

    InlinedVector<core::LocOffsets, 2> argLocs{loc.offsets()};
    core::CallLocs locs{
        ctx.file, loc.offsets(), loc.offsets(), loc.offsets(), argLocs,
    };

    core::DispatchArgs dispatchArgs{core::Names::flatten(), locs,    1,   args, recvType.type, recvType,
                                    recvType.type,          nullptr, loc, true, false,         currentMethodName};

    auto dispatched = recvType.type.dispatchCall(ctx, dispatchArgs);
    if (dispatched.main.errors.empty()) {
        return std::move(dispatched.returnType);
    }

    return mapType;
}

namespace {

// Reports an error if the write `bind` changes the type of a variable inside a loop or block.
void checkLoopTypeChange(core::Context ctx, const cfg::CFG &inWhat, const cfg::Binding &bind, core::TypeAndOrigins &tp,
                         const core::TypeAndOrigins &cur, bool asGoodAs,
                         core::ErrorSection::Collector &errorDetailsCollector, core::Loc ownerLoc) {
    if (!asGoodAs || (tp.type.isUntyped() && !cur.type.isUntyped())) {
        if (auto ident = cfg::cast_instruction<cfg::Ident>(bind.value)) {
            // See cfg/builder/builder_walk.cc for an explanation of why this is here.
            if (ident->what.data(inWhat)._name == core::Names::blockBreakAssign()) {
                return;
            }

            if (ident->what.data(inWhat)._name == core::Names::selfRestore()) {
                // this is a restoration of `self` variable.
                // our current analysis isn't smart enough to see that it's safe to do this by
                // construction either https://github.com/sorbet/sorbet/issues/222 or
                // https://github.com/sorbet/sorbet/issues/224 should allow us to remove this
                // case
                return;
            }
        }
        if (auto e = ctx.beginError(bind.loc, core::errors::Infer::PinnedVariableMismatch)) {
            e.setHeader("Changing the type of a variable is not permitted in loops and blocks");
            e.addErrorSection(
                core::ErrorSection(core::ErrorColors::format("Existing variable has type: `{}`", cur.type.show(ctx))));
            e.addErrorSection(core::ErrorSection(
                core::ErrorColors::format("Attempting to change type to: `{}`\n", tp.type.show(ctx))));

            if (cur.origins.size() == 1 && cur.origins[0].exists() &&
                // sometimes a variable has a given type because of a constant outside this method
                ctx.locAt(inWhat.loc).contains(cur.origins[0]) &&
                // don't attempt to insert a `T.let` into the method params list
                (inWhat.symbol.data(ctx)->name.isAnyStaticInitName(ctx) ||
                 !ctx.locAt(inWhat.declLoc).contains(cur.origins[0]))) {
                auto suggest = core::Types::any(ctx, dropConstructor(ctx, tp.origins[0], tp.type), cur.type);
                auto replacement = suggest.show(ctx, core::ShowOptions().withUseValidSyntax());
                e.replaceWith(fmt::format("Initialize as `{}`", replacement), cur.origins[0], "T.let({}, {})",
                              cur.origins[0].source(ctx).value(), replacement);
            } else {
                e.addErrorSection(core::ErrorSection("Original type from:", cur.origins2Explanations(ctx, ownerLoc)));
            }
            e.addErrorSections(move(errorDetailsCollector));

            if (!cur.origins.empty() && !tp.origins.empty() &&
                absl::c_any_of(cur.origins, [&](auto loc) { return loc.source(ctx) == "rescue"; }) &&
                absl::c_any_of(tp.origins, [&](auto loc) { return loc.source(ctx) == "rescue"; })) {
                e.addErrorNote("The exception variables of two `{}` blocks conflict with each other because\n"
                               "    the second is inside a loop. Either use `{}` to initialize the exception\n"
                               "    variable before the first `{}`, or pick unique variable names.\n",
                               "rescue", "T.let", "rescue");
            }
        }

        tp.type = core::Types::untypedUntracked();
    }
}

} // namespace

core::TypePtr Environment::processBinding(
    core::Context ctx, const cfg::CFG &inWhat, cfg::Binding &bind, int loopCount, cfg::MinLoops bindMinLoops,
    KnowledgeFilter &knowledgeFilter, core::TypeConstraint &constr, const core::TypePtr &methodReturnType,
    const optional<cfg::BasicBlock::BlockExitCondInfo> &parentUpdateKnowledgeReceiver, bool deadOnEntry) {
    try {
        core::TypeAndOrigins tp;
        bool noLoopChecking = cfg::isa_instruction<cfg::Alias>(bind.value) ||
                              cfg::isa_instruction<cfg::LoadArg>(bind.value) ||
                              bind.bind.variable == cfg::LocalRef::selfVariable();

        bool checkFullyDefined = true;
        const core::lsp::Query &lspQuery = ctx.state.lspQuery;
        bool lspQueryMatch = lspQuery.matchesLoc(ctx.locAt(bind.loc));

        typecase(
            bind.value,
            [&](cfg::Send &send) {
                // Overwrite lspQueryMatch for send nodes, so that we only produce a result when
                // hovering over the method or arguments (not the block)
                auto locWithoutBlock = send.locWithoutBlock(bind.loc);
                if (lspQueryMatch && locWithoutBlock.exists() && !locWithoutBlock.empty()) {
                    lspQueryMatch = lspQuery.matchesLoc(ctx.locAt(locWithoutBlock));
                }

                InlinedVector<const core::TypeAndOrigins *, 2> args;

                args.reserve(send.numArgs);
                for (auto [var, type] : send.argSpan()) {
                    args.emplace_back(&getAndFillTypeAndOrigin(var, type));
                }

                const core::TypeAndOrigins &recvType = getAndFillTypeAndOrigin(send.recv);
                if (send.link.exists()) {
                    checkFullyDefined = false;
                }
                core::CallLocs locs{
                    ctx.file, bind.loc, send.receiverLoc, send.funLoc, send.argLocs(),
                };

                // This is the main place where we type check a method, so we default by assuming
                // that we want to report all errors (suppressing nothing).
                auto suppressErrors = false;
                core::DispatchArgs dispatchArgs{send.fun,        locs,
                                                send.numPosArgs, args,
                                                recvType.type,   recvType,
                                                recvType.type,   send.link.data(inWhat).get(),
                                                ownerLoc,        send.isPrivateOk,
                                                suppressErrors,  inWhat.symbol.data(ctx)->name};
                auto dispatched = recvType.type.dispatchCall(ctx, dispatchArgs);

                auto it = &dispatched;
                while (it != nullptr) {
                    for (auto &err : it->main.errors) {
                        if (err->what != core::errors::Infer::UnknownMethod ||
                            !parentUpdateKnowledgeReceiver.has_value()) {
                            ctx.state._error(std::move(err));
                            continue;
                        }

                        auto &parentRecv = parentUpdateKnowledgeReceiver.value();
                        auto recvLoc = ctx.locAt(send.receiverLoc);
                        auto parentRecvLoc = ctx.locAt(parentRecv.loc);

                        if (recvLoc.source(ctx) != parentRecvLoc.source(ctx) ||
                            !core::Types::equivNoUntyped(ctx, recvType.type, parentRecv.recv.type)) {
                            // Safeguard against most unrelated missing method errors
                            // Out of ~~laziness~~ simplicitity, this does not account for things
                            // like `==` or `===` where the relevant type to check is arg0, not recv
                            ctx.state._error(std::move(err));
                            continue;
                        }

                        if (auto e = ctx.state.beginError(err->loc, core::errors::Infer::UnknownMethod)) {
                            e.setHeader("{}", err->header);

                            // This copies the section intentionally (no auto&) because all err fields are const
                            for (auto section : err->sections) {
                                if (!absl::StartsWith(section.header, "Autocorrect") &&
                                    !absl::StartsWith(section.header, "Did you mean")) {
                                    // Calling addAutocorrect below recreates the sections that go with autocorrects
                                    e.addErrorSection(std::move(section));
                                }
                            }

                            e.addErrorSection(core::ErrorSection(
                                "Possible misuse of flow-sensitive typing:",
                                {
                                    core::ErrorLine::from(
                                        parentRecvLoc,
                                        "The preceding condition calls `{}` on an expression, not a variable",
                                        parentRecv.fun.show(ctx)),
                                    core::ErrorLine::fromWithoutLoc(
                                        "Sorbet only tracks flow-sensitive knowledge on variables, not methods."),
                                    core::ErrorLine::fromWithoutLoc(
                                        "See https://sorbet.org/docs/flow-sensitive#limitations-of-flow-sensitivity"),
                                    core::ErrorLine::fromWithoutLoc(
                                        "To fix, refactor so the `{}` call is on a variable and use that variable "
                                        "everywhere{}",
                                        parentRecv.fun.show(ctx),
                                        err->autocorrects.empty()
                                            ? "."
                                            : ",\n    or accept the autocorrect to silence this error."),
                                }));

                            // It would be nice to report an autocorrect suggestion to factor out a
                            // variable, but we don't have an easy way to find all expressions in
                            // the body that would need to be factored out. So we pass through any
                            // autocorrects untouched.

                            // This copies the section intentionally (no auto&) because all err fields are const
                            for (auto autocorrect : err->autocorrects) {
                                e.addAutocorrect(std::move(autocorrect));
                            }
                        }
                    }

                    if (it->main.method.exists() && it->main.method.data(ctx)->flags.isPackagePrivate) {
                        core::ClassOrModuleRef klass = it->main.method.data(ctx)->owner;
                        // Namer reports an error for a package-private method whose owner has no package,
                        // but still sets the flag.
                        if (klass.exists() && klass.data(ctx)->package.exists()) {
                            auto &db = ctx.state.packageDB();
                            auto curPkg = db.getPackageNameForFile(ctx.file);
                            if (curPkg.exists()) {
                                auto &info = db.getPackageInfo(curPkg);
                                if (!info.canAccessInternalsOf(klass.data(ctx)->package)) {
                                    if (auto e = ctx.beginError(bind.loc, core::errors::Infer::PackagePrivateMethod)) {
                                        e.setHeader("Method `{}` on `{}` is package-private and cannot be called from "
                                                    "package `{}`",
                                                    it->main.method.data(ctx)->name.show(ctx), klass.show(ctx),
                                                    curPkg.owner.show(ctx));
                                        e.addErrorLine(it->main.method.data(ctx)->loc(), "Defined in `{}` here",
                                                       it->main.method.data(ctx)->owner.show(ctx));
                                    }
                                }
                            }
                        }
                    }

                    lspQueryMatch = lspQueryMatch || lspQuery.matchesSymbol(it->main.method);
                    it = it->secondary.get();
                }
                shared_ptr<core::DispatchResult> retainedResult;
                if (send.link.exists()) {
                    // this type should never be used, thus we put a useless type
                    tp.type = core::Types::void_();
                } else {
                    tp.type = dispatched.returnType;
                }
                if (send.link.exists() || lspQueryMatch) {
                    retainedResult = make_shared<core::DispatchResult>(std::move(dispatched));
                }
                if (send.link.exists()) {
                    // This should eventually become ENFORCEs but currently they are wrong
                    if (!retainedResult->main.blockReturnType) {
                        // TODO(jez) This only looks at the main component!
                        retainedResult->main.blockReturnType = core::Types::untyped(retainedResult->main.method);
                    }
                    if (!retainedResult->main.blockPreType) {
                        // TODO(jez) This only looks at the main component!
                        retainedResult->main.blockPreType = core::Types::untyped(retainedResult->main.method);
                    }
                    ENFORCE(retainedResult->main.returnTypeBeforeSolve);
                }

                // For `case x; when X ...`, desugar produces `X.===(x)`, but with
                // a zero-length funLoc.  We tried producing a zero-length loc for
                // the entire send so there would never be a match here, but that
                // interacted poorly with a number of testcases (see discussion in
                // https://github.com/sorbet/sorbet/pull/5015).  The next-best thing
                // seemed to be detecting `===` calls that appear to have been produced
                // by desugar and redacting the `SendResponse` so LSP features work
                // more like developers expect.
                const bool isDesugarTripleEqSend = send.fun == core::Names::tripleEq() && send.funLoc.empty();
                // Something like `X = Foo` will be rewritten to `X = Magic.<suggest-constant-type>(Foo)` if `Foo` fails
                // to resolve. We don't want to report a send response for the <suggest-constant-type> call here.
                const bool isSuggestConstantType = send.fun == core::Names::suggestConstantType();

                const bool ignoreSendForLSPQuery = isDesugarTripleEqSend || isSuggestConstantType;
                if (lspQueryMatch && !ignoreSendForLSPQuery) {
                    auto fun = send.fun;
                    if (fun == core::Names::checkAndAnd() || fun == core::Names::callWithSplat() ||
                        fun == core::Names::callWithBlockPass() || fun == core::Names::callWithSplatAndBlockPass()) {
                        ENFORCE(send.numPosArgs > 2, "Desugar invariant");
                        auto lit = core::cast_type_nonnull<core::NamedLiteralType>(args[1]->type);
                        ENFORCE(lit.kind == core::NamedLiteralType::Kind::Symbol);
                        fun = lit.name;
                    }
                    core::lsp::QueryResponse::pushQueryResponse(
                        ctx,
                        core::lsp::SendResponse(retainedResult, send.argLocs(), send.argTypes(), fun, send.fun,
                                                ctx.owner.asMethodRef(), send.isPrivateOk, send.numPosArgs, ctx.file,
                                                bind.loc, send.receiverLoc, send.funLoc, locWithoutBlock));
                }
                if (send.link.exists()) {
                    send.link.data(inWhat)->result = move(retainedResult);
                }
                if (send.fun == core::Names::toHashDup()) {
                    ENFORCE(send.numArgs == 1, "Desugar invariant");
                    tp.origins = args[0]->origins;
                }
                tp.origins.emplace_back(ctx.locAt(bind.loc));
            },
            [&](cfg::Ident &i) {
                const core::TypeAndOrigins &typeAndOrigin = getTypeAndOrigin(i.what);
                tp.type = typeAndOrigin.type;

                // If we're assigning to a temporary, inherit the origins of the RHS, otherwise the origin will be this
                // declaration. There are some additional exceptions listed below where we inherit the RHS despite
                // having a non-synthetic LHS:
                // * if we're assigning to `self` we inherit the RHS to avoid introducing an additional definition site
                //   of `self`
                // * if the RHS is `<exceptionValue>` we inherit the RHS to propagate locations that include `rescue`
                //   and enables more targeted advice when reporting pinning errors below.
                if (bind.bind.variable.isSyntheticTemporary(inWhat) ||
                    bind.bind.variable == cfg::LocalRef::selfVariable() ||
                    i.what.data(inWhat)._name == core::Names::exceptionValue()) {
                    tp.origins = typeAndOrigin.origins;
                } else {
                    tp.origins.emplace_back(ctx.locAt(bind.loc));
                }

                if (lspQueryMatch && !bind.value.isSynthetic()) {
                    core::lsp::QueryResponse::pushQueryResponse(
                        ctx, core::lsp::IdentResponse(ctx.locAt(bind.loc), i.what.data(inWhat), tp,
                                                      ctx.owner.asMethodRef(), ctx.locAt(inWhat.loc)));
                }

                ENFORCE(!tp.origins.empty(), "Inferencer did not assign location");
            },
            [&](cfg::Alias &a) {
                core::SymbolRef symbol = a.what.dealias(ctx);
                if (symbol.isClassOrModule()) {
                    if (symbol == core::Symbols::StubModule()) {
                        tp.type = core::Types::untyped(a.what);
                    } else {
                        auto singletonClass = symbol.asClassOrModuleRef().data(ctx)->lookupSingletonClass(ctx);
                        ENFORCE(singletonClass.exists(), "Every class should have a singleton class by now.");
                        tp.type = singletonClass.data(ctx)->externalType();
                    }
                    tp.origins.emplace_back(ctx.locAt(bind.loc));
                } else if (symbol.isField(ctx) ||
                           (symbol.isStaticField(ctx) &&
                            !symbol.asFieldRef().data(ctx)->flags.isStaticFieldTypeAlias) ||
                           symbol.isTypeMember()) {
                    const auto &resultType = symbol.resultType(ctx);
                    if (resultType != nullptr) {
                        if (symbol.isTypeMember()) {
                            auto tm = symbol.asTypeMemberRef();
                            if (tm.data(ctx)->flags.isFixed) {
                                // pick the upper bound here, as
                                // isFixed() => lowerBound == upperBound.
                                auto lambdaParam = core::cast_type<core::LambdaParam>(resultType);
                                ENFORCE(lambdaParam != nullptr);
                                tp.type = core::make_type<core::MetaType>(lambdaParam->upperBound);
                            } else {
                                tp.type = core::make_type<core::MetaType>(core::make_type<core::SelfTypeParam>(symbol));
                            }
                        } else if (symbol.isField(ctx)) {
                            auto field = symbol.asFieldRef();
                            auto enclosingClass = ctx.owner.enclosingClass(ctx);
                            tp.type = core::Types::resultTypeAsSeenFrom(ctx, field.data(ctx)->resultType,
                                                                        field.data(ctx)->owner, enclosingClass,
                                                                        enclosingClass.data(ctx)->selfTypeArgs(ctx));
                        } else {
                            tp.type = resultType;
                        }
                        tp.origins.emplace_back(symbol.loc(ctx));
                    } else {
                        tp.origins.emplace_back(core::Loc::none());
                        tp.type = core::Types::untyped(symbol);
                    }
                } else if (symbol.isTypeAlias(ctx)) {
                    auto sym = symbol.asFieldRef();
                    ENFORCE(sym.data(ctx)->resultType != nullptr);
                    tp.origins.emplace_back(sym.data(ctx)->loc());
                    tp.type = core::make_type<core::MetaType>(sym.data(ctx)->resultType);
                } else if (symbol.isTypeParameter()) {
                    auto sym = symbol.asTypeParameterRef();
                    ENFORCE(sym.data(ctx)->resultType != nullptr);
                    tp.origins.emplace_back(ctx.locAt(bind.loc));

                    auto owner = ctx.owner.asMethodRef();
                    auto klass = owner.data(ctx)->owner;
                    ENFORCE(sym.data(ctx)->resultType != nullptr);
                    auto instantiated = core::Types::resultTypeAsSeenFromSelf(ctx, sym.data(ctx)->resultType, klass);
                    if (owner.data(ctx)->flags.isGenericMethod) {
                        // instantiate requires a frozen constraint, but the constraint might not be
                        // frozen when we're running in guessTypes mode (and we never guess types if
                        // the method is already generic).
                        instantiated = core::Types::instantiateTypeVars(ctx, instantiated, constr);
                    }
                    tp.type = core::make_type<core::MetaType>(instantiated);
                } else {
                    Exception::notImplemented();
                }

                pinnedTypes[bind.bind.variable] = tp;
            },
            [&](cfg::SolveConstraint &i) {
                core::TypePtr type;
                // TODO: this should repeat the same dance with Or and And components that dispatchCall does
                auto &link = i.link.data(inWhat);
                const auto &main = link->result->main;
                if (main.constr) {
                    if (!main.constr->solve(ctx)) {
                        if (auto e = ctx.beginError(bind.loc, core::errors::Infer::GenericMethodConstraintUnsolved)) {
                            e.setHeader("Could not find valid instantiation of type parameters for `{}`",
                                        main.method.show(ctx));
                            e.addErrorLine(main.method.data(ctx)->loc(), "`{}` defined here", main.method.show(ctx));
                            e.addErrorSection(main.constr->explain(ctx));
                        }
                        type = core::Types::untypedUntracked();
                    } else {
                        type = core::Types::instantiateTypeVars(ctx, main.returnTypeBeforeSolve, *main.constr);
                    }
                    // Write back into the DispatchResult so that retained results affect LSP queries.
                    // (Note that the SendResponse has already been pushed, with a shared_ptr to the
                    // DispatchResult we're mutating here)
                    link->result->returnType = type;
                } else {
                    type = link->result->returnType;
                }
                auto loc = ctx.locAt(bind.loc);
                type = flatmapHack(ctx, main.receiver, type, link->fun, loc, inWhat.symbol.data(ctx)->name);
                tp.type = std::move(type);
                tp.origins.emplace_back(loc);
            },
            [&](cfg::LoadArg &i) {
                /* read type from info filled by define_method */
                /*
                 * TODO(nelhage): This should arguably use the klass and targs
                 * off of i->receiver. Right now these should always be
                 * identical, but if we ever typecheck methods on contexts
                 * outside the context in which they are defined, we would want
                 * to respect that.
                 *
                 * For now we can at least enforce a little consistency.
                 */
                ENFORCE(ctx.owner == i.method);

                const auto &argInfo = i.argument(ctx);
                if (bind.bind.variable.data(inWhat)._name == core::Names::fwdArgs()) {
                    // This is a bit of a hack. Right now, using `...` is particularly punishing.
                    // It's frequently used by low-level code that doesn't actually benefit from
                    // tracking types on the method call, and then the user gets an error saying
                    // "Splats are only supported where the size of the array is known statically"
                    // to which the only answer is downgrade the file or tack on a T.unsafe,
                    // assuming you can't refactor the code to pass arguments explicitly.
                    // In performance-sensitive code, even using `T.unsafe` sometimes might slow
                    // down a piece of code, and it's just noise.
                    //
                    // Eventually, we might want to have first-class support for argument
                    // forwarding, but in the mean time, let's just ignore it.
                    tp.type = core::Types::untyped(i.method);
                } else {
                    tp.type = argInfo.parameterTypeAsSeenByImplementation(ctx, constr);
                }
                if (argInfo.flags.isBlock && tp.type.isBottom()) {
                    // We use `T.noreturn` to prevent passing blocks to methods. If you then try to
                    // use such a block in the method body, you'd get a hard-to-understand "This
                    // code is unreachable" error. Also: in LSP, we don't removeDeadAssigns, which
                    // means that even if you _don't_ mention the block arg, we still might
                    // construct an environment where the block arg is live and also typed as
                    // `T.noreturn`, thus marking the block as unreachable and preventing inference
                    // in it (i.e., preventing hover queries from working).
                    //
                    // To short circuit all of this, we treat a block that is not meant to be given
                    // a value as `NilClass` in the body (which is what the type of the `&blk`
                    // parameter would be if not passed a block at runtime).
                    tp.type = core::Types::nilClass();
                }
                tp.origins.emplace_back(ctx.locAt(bind.loc));

                if (lspQuery.matchesLoc(argInfo.loc)) {
                    core::lsp::QueryResponse::pushQueryResponse(
                        ctx, core::lsp::IdentResponse(argInfo.loc, bind.bind.variable.data(inWhat), tp,
                                                      ctx.owner.asMethodRef(), ctx.locAt(inWhat.loc)));
                }
            },
            [&](cfg::ArgPresent &i) {
                // Return an unanalyzable boolean value that indicates whether or not arg was provided
                // It's unanalyzable because it varies by each individual call site.
                ENFORCE(ctx.owner == i.method);

                tp.type = core::Types::Boolean();
                tp.origins.emplace_back(ctx.locAt(bind.loc));
            },
            [&](cfg::LoadYieldParams &insn) {
                auto &link = insn.link.data(inWhat);
                ENFORCE(link);
                ENFORCE(link->result);
                ENFORCE(link->result->main.blockPreType);

                // Drop nil before asking for call arguments. `blockPreType` keeps nilability so
                // optional blocks type-check correctly at the call site, but once we're inside a
                // block body the block was definitely provided. Leaving NilClass in the union makes
                // getCallArguments glb against NilClass#call (often inherited from a polluted
                // Object#call, e.g. via Class.new), which can produce T.noreturn and mark the block
                // unreachable. See https://github.com/sorbet/sorbet/issues/8304
                auto &procType = link->result->main.blockPreType;
                auto params = core::Types::dropNil(ctx, procType).getCallArguments(ctx, core::Names::call());
                auto it = link->result->secondary.get();
                while (it != nullptr) {
                    auto &secondaryProcType = it->main.blockPreType;
                    if (secondaryProcType != nullptr) {
                        auto secondaryParams =
                            core::Types::dropNil(ctx, secondaryProcType).getCallArguments(ctx, core::Names::call());
                        switch (link->result->secondaryKind) {
                            case core::DispatchResult::Combinator::OR:
                                params = core::Types::any(ctx, params, secondaryParams);
                                break;
                            case core::DispatchResult::Combinator::AND:
                                params = core::Types::all(ctx, params, secondaryParams);
                                break;
                        }
                    } else {
                        // One of the components doesn't have a blockPreType. An error was already
                        // reported by calls.cc (like "Method `.map` doesn't exist on `NilClass`")
                        // Here, we just want to not crash.
                        //
                        // We could do something like set `params` to `T.untyped`, but it's probably
                        // nicer to let it be whatever it would have been. This way they'll get
                        // completion results as if the previous type error was fixed. So do nothing.
                    }

                    it = it->secondary.get();
                }

                // A multi-arg proc, if provided a single arg which is an array,
                // will implicitly splat it out.
                //
                // TODO(nelhage): If this block is a lambda, not a proc, this
                // rule doesn't apply. We don't model the distinction accurately
                // yet.
                auto &blkParams = link->paramFlags;
                auto tuple = core::cast_type<core::TupleType>(params);
                if (blkParams.size() > 1 && !blkParams.front().isRepeated && tuple && tuple->elems.size() == 1 &&
                    tuple->elems.front().derivesFrom(ctx, core::Symbols::Array())) {
                    tp.type = std::move(tuple->elems.front());
                } else if (params == nullptr) {
                    tp.type = core::Types::untyped(core::Symbols::Magic_UntypedSource_LoadYieldParams());
                } else {
                    tp.type = params;
                }
                tp.origins.emplace_back(ctx.locAt(bind.loc));
            },
            [&](cfg::YieldParamPresent &i) {
                // Return an unanalyzable boolean value that indicates whether or not arg was provided
                // It's unanalyzable because it varies by each individual call site.
                tp.type = core::Types::Boolean();
                tp.origins.emplace_back(ctx.locAt(bind.loc));
            },
            [&](cfg::YieldLoadArg &i) {
                // Mixing positional and rest args in blocks is not well supported.
                // Use these special cases for now.
                // TODO: handle kwsplats here as well.
                if (i.flags.isRepeated) {
                    if (i.argId == 0) {
                        const core::TypeAndOrigins &argsType = getAndFillTypeAndOrigin(i.yieldParam);
                        tp.type = argsType.type;
                    } else {
                        tp.type = core::Types::untyped(core::Symbols::Magic_UntypedSource_YieldLoadArg());
                    }
                    tp.origins.emplace_back(ctx.locAt(bind.loc));
                    return;
                }

                // Fetch the type for the argument out of the parameters for the block
                // by simulating a blockParam[i] call.
                const core::TypeAndOrigins &recvType = getAndFillTypeAndOrigin(i.yieldParam);

                if (recvType.type.isUntyped()) {
                    // This avoids reporting an untyped usage for ->(x) { 0 }. Sorbet would
                    // initialize the type of the local `x` by calling <blk>.[](0), which makes it
                    // look like we're "using" an untyped value, but that's purely internal to
                    // Sorbet. By early returning here, we'll only report an untyped usage if that
                    // real argument ends up then getting used.
                    tp.type = recvType.type;
                } else {
                    core::TypePtr argType = core::make_type<core::IntegerLiteralType>((int64_t)i.argId);

                    core::TypeAndOrigins arg{argType, recvType.origins};
                    InlinedVector<const core::TypeAndOrigins *, 2> args;
                    args.emplace_back(&arg);

                    InlinedVector<core::LocOffsets, 2> argLocs;
                    argLocs.emplace_back(bind.loc);
                    core::CallLocs locs{
                        ctx.file, bind.loc, bind.loc, bind.loc, argLocs,
                    };

                    const auto numPosArgs = 1;
                    const auto suppressErrors = true;
                    const auto isPrivateOk = true;
                    core::DispatchArgs dispatchArgs{core::Names::squareBrackets(),
                                                    locs,
                                                    numPosArgs,
                                                    args,
                                                    recvType.type,
                                                    recvType,
                                                    recvType.type,
                                                    nullptr,
                                                    ctx.locAt(bind.loc),
                                                    isPrivateOk,
                                                    suppressErrors,
                                                    inWhat.symbol.data(ctx)->name};
                    auto dispatched = recvType.type.dispatchCall(ctx, dispatchArgs);
                    tp.type = dispatched.returnType;
                }
                tp.origins.emplace_back(ctx.locAt(bind.loc));

                if (lspQueryMatch) {
                    core::lsp::QueryResponse::pushQueryResponse(
                        ctx, core::lsp::IdentResponse(ctx.locAt(bind.loc), bind.bind.variable.data(inWhat), tp,
                                                      ctx.owner.asMethodRef(), ctx.locAt(inWhat.loc)));
                }
            },
            [&](cfg::Return &i) {
                tp.type = core::Types::bottom();
                tp.origins.emplace_back(ctx.locAt(bind.loc));

                auto expectedReturnType = methodReturnType;

                const core::TypeAndOrigins &typeAndOrigin = getAndFillTypeAndOrigin(i.what);
                if (expectedReturnType == core::Types::void_()) {
                    expectedReturnType = core::Types::top();
                }
                core::ErrorSection::Collector errorDetailsCollector;
                if (!core::Types::isSubTypeUnderConstraint(ctx, constr, typeAndOrigin.type, expectedReturnType,
                                                           core::UntypedMode::AlwaysCompatible,
                                                           errorDetailsCollector)) {
                    if (auto e = ctx.beginError(bind.loc, core::errors::Infer::ReturnTypeMismatch)) {
                        auto owner = ctx.owner;
                        e.setHeader("Expected `{}` but found `{}` for method result type", expectedReturnType.show(ctx),
                                    typeAndOrigin.type.show(ctx));
                        auto for_ = core::ErrorColors::format("result type of method `{}`", owner.name(ctx).show(ctx));
                        e.addErrorSection(
                            core::TypeAndOrigins::explainExpected(ctx, expectedReturnType, owner.loc(ctx), for_));
                        e.addErrorSection(typeAndOrigin.explainGot(ctx, ownerLoc));
                        e.addErrorSections(move(errorDetailsCollector));
                        if (i.whatLoc.exists() && i.whatLoc.empty()) {
                            core::TypeErrorDiagnostics::maybeInsertElse(ctx, e, ctx.locAt(i.whatLoc),
                                                                        ctx.owner.enclosingClass(ctx));
                        } else if (i.whatLoc != inWhat.implicitReturnLoc && i.whatLoc != inWhat.loc &&
                                   i.whatLoc != inWhat.declLoc) {
                            // Don't offer to wrap the `end` keyword of an implicit return, or the whole
                            // method definition, which is what a method synthesized by a DSL (e.g.,
                            // `attr_writer`) uses as the loc of its return value.
                            auto replaceLoc = ctx.locAt(i.whatLoc);
                            core::TypeErrorDiagnostics::maybeAutocorrect(ctx, e, replaceLoc, constr, expectedReturnType,
                                                                         typeAndOrigin.type);
                        }
                    }
                } else if (!expectedReturnType.isUntyped() && !expectedReturnType.isTop() &&
                           typeAndOrigin.type.isUntyped()) {
                    auto what = core::errors::Infer::errorClassForUntyped(ctx, ctx.file, typeAndOrigin.type);

                    // Computing the precise loc for reporting requires line breaks, which
                    // in turn requires the source of the file.  In a world where we don't
                    // always keep the source around, materializing that source can be
                    // expensive, and the untyped error being reported here only matters
                    // at `typed: strong`.  To avoid materializing that source, we check
                    // whether the error would even matter in the first place.
                    if (!ctx.state.shouldReportErrorOn(ctx.file, what)) {
                        return;
                    }
                    auto errLoc = ctx.locAt(bind.loc).truncateToFirstLine(ctx);
                    if (auto e = ctx.state.beginError(errLoc, what)) {
                        e.setHeader("Value returned from method `{}` is `{}`", ctx.owner.name(ctx).show(ctx),
                                    "T.untyped");
                        core::TypeErrorDiagnostics::explainUntyped(ctx, e, what, typeAndOrigin, ownerLoc);
                    }
                }
            },
            [&](cfg::BlockReturn &i) {
                auto &link = i.link.data(inWhat);
                ENFORCE(link);
                ENFORCE(link->result->main.blockReturnType != nullptr);

                const core::TypeAndOrigins &typeAndOrigin = getAndFillTypeAndOrigin(i.what);
                auto expectedType = link->result->main.blockReturnType;
                if (core::Types::isSubType(ctx, core::Types::void_(), expectedType)) {
                    expectedType = core::Types::top();
                }
                bool isSubtype;
                core::ErrorSection::Collector errorDetailsCollector;
                if (link->result->main.constr) {
                    isSubtype = core::Types::isSubTypeUnderConstraint(
                        ctx, *link->result->main.constr, typeAndOrigin.type, expectedType,
                        core::UntypedMode::AlwaysCompatible, errorDetailsCollector);
                } else {
                    isSubtype = core::Types::isSubType(ctx, typeAndOrigin.type, expectedType, errorDetailsCollector);
                }
                if (!isSubtype) {
                    if (auto e = ctx.beginError(bind.loc, core::errors::Infer::ReturnTypeMismatch)) {
                        e.setHeader("Expected `{}` but found `{}` for block result type", expectedType.show(ctx),
                                    typeAndOrigin.type.show(ctx));

                        const auto &bspec = link->result->main.method.data(ctx)->parameters.back();
                        ENFORCE(bspec.flags.isBlock, "The last symbol must be the block arg");
                        e.addErrorSection(
                            core::TypeAndOrigins::explainExpected(ctx, expectedType, bspec.loc, "block result type"));

                        e.addErrorSection(typeAndOrigin.explainGot(ctx, ownerLoc));
                        e.addErrorSections(move(errorDetailsCollector));
                    }
                } else if (!expectedType.isUntyped() && !expectedType.isTop() && typeAndOrigin.type.isUntyped()) {
                    auto what = core::errors::Infer::errorClassForUntyped(ctx, ctx.file, typeAndOrigin.type);
                    if (auto e = ctx.beginError(bind.loc, what)) {
                        e.setHeader("Value returned from block is `{}`", "T.untyped");
                        core::TypeErrorDiagnostics::explainUntyped(ctx, e, what, typeAndOrigin, ownerLoc);
                    }
                }

                tp.type = core::Types::bottom();
                tp.origins.emplace_back(ctx.locAt(bind.loc));
            },
            [&](cfg::Literal &i) {
                tp.type = i.value;
                tp.origins.emplace_back(ctx.locAt(bind.loc));

                if (lspQueryMatch) {
                    core::lsp::QueryResponse::pushQueryResponse(ctx,
                                                                core::lsp::LiteralResponse(ctx.locAt(bind.loc), tp));
                }
            },
            [&](cfg::TAbsurd &i) {
                const core::TypeAndOrigins &typeAndOrigin = getTypeAndOrigin(i.what.variable);

                // Dead-entry blocks may be checked using types from before an impossible condition.
                // In a live-entry block, however, a preceding noreturn call must not hide a
                // non-exhaustive argument.
                auto absurdIsUnreachable = deadOnEntry || typeAndOrigin.type.isBottom();
                if (!absurdIsUnreachable) {
                    if (auto e = ctx.beginError(bind.loc, core::errors::Infer::NotExhaustive)) {
                        if (typeAndOrigin.type.isUntyped()) {
                            e.setHeader("Control flow could reach `{}` because argument was `{}`", "T.absurd",
                                        "T.untyped");
                        } else {
                            e.setHeader("Control flow could reach `{}` because the type `{}` wasn't handled",
                                        "T.absurd", typeAndOrigin.type.show(ctx));
                        }
                        e.addErrorSection(typeAndOrigin.explainGot(ctx, ownerLoc));
                    }
                }

                tp.type = core::Types::bottom();
                tp.origins.emplace_back(ctx.locAt(bind.loc));
            },
            [&](cfg::KeepAlive &i) {
                tp.type = core::Types::untypedUntracked();
                tp.origins.emplace_back(ctx.locAt(bind.loc));
            },
            [&](cfg::GetCurrentException &i) {
                tp.type = core::Types::any(ctx, core::make_type<core::ClassType>(core::Symbols::Exception()),
                                           core::Types::nilClass());
                tp.origins.emplace_back(ctx.locAt(bind.loc));
            },
            [&](cfg::LoadSelf &l) {
                auto &link = l.link.data(inWhat);
                ENFORCE(link);
                auto tpo = getTypeFromRebind(ctx, link->result->main, l.fallback);
                auto it = link->result->secondary.get();
                while (it != nullptr) {
                    auto secondaryTpo = getTypeFromRebind(ctx, it->main, l.fallback);
                    switch (link->result->secondaryKind) {
                        case core::DispatchResult::Combinator::OR:
                            tpo.type = core::Types::any(ctx, tpo.type, secondaryTpo.type);
                            break;
                        case core::DispatchResult::Combinator::AND:
                            tpo.type = core::Types::all(ctx, tpo.type, secondaryTpo.type);
                            break;
                    }
                    tpo.origins.insert(tpo.origins.begin(), make_move_iterator(secondaryTpo.origins.begin()),
                                       make_move_iterator(secondaryTpo.origins.end()));

                    it = it->secondary.get();
                }

                tp = tpo;
            },
            [&](cfg::Cast &c) {
                auto klass = ctx.owner.enclosingClass(ctx);

                auto castType = core::Types::resultTypeAsSeenFromSelf(ctx, c.type, klass);

                if (inWhat.symbol.data(ctx)->flags.isGenericMethod) {
                    // ^ This mimics the check in LoadArg's call to parameterTypeAsSeenByImplementation
                    // It instantiates any `T.type_parameter(:U)`'s in the type (which are only
                    // valid in a method body if the method's signature is generic).
                    castType = core::Types::instantiateTypeVars(ctx, castType, constr);
                }

                tp.type = castType;
                tp.origins.emplace_back(ctx.locAt(bind.loc));

                if (!hasType(ctx, bind.bind.variable)) {
                    noLoopChecking = true;
                }

                const core::TypeAndOrigins &ty = getTypeAndOrigin(c.value);
                ENFORCE(c.cast != core::Names::uncheckedLet() && c.cast != core::Names::bind() &&
                        c.cast != core::Names::syntheticBind());

                // TODO(jez) Should we allow `T.let` / `T.cast` opt out of the untyped code error?
                if (c.cast != core::Names::cast()) {
                    core::ErrorSection::Collector errorDetailsCollector;
                    if (c.cast == core::Names::assertType() && ty.type.isUntyped()) {
                        if (auto e = ctx.beginError(bind.loc, core::errors::Infer::CastTypeMismatch)) {
                            e.setHeader("Expected a type but found `{}` for `{}`", "T.untyped", "T.assert_type!");
                            e.addErrorSection(ty.explainGot(ctx, ownerLoc));
                            e.addErrorNote("You may need to add additional `{}` annotations", "sig");
                        }
                    } else if (!core::Types::isSubType(ctx, ty.type, castType, errorDetailsCollector)) {
                        if (c.cast == core::Names::assumeType()) {
                            if (auto e = ctx.beginError(bind.loc, core::errors::Infer::IncorrectlyAssumedType)) {
                                e.setHeader("Assumed expression had type `{}` but found `{}`", castType.show(ctx),
                                            ty.type.show(ctx));
                                e.addErrorSection(ty.explainGot(ctx, ownerLoc));
                                e.addErrorSections(move(errorDetailsCollector));
                                e.addErrorNote("Please add an explicit type annotation to correct this assumption");
                                if (bind.loc.exists() && c.valueLoc.exists()) {
                                    e.replaceWith("Add explicit annotation", ctx.locAt(bind.loc), "T.let({}, {})",
                                                  ctx.locAt(c.valueLoc).source(ctx).value(), ty.type.show(ctx));
                                }
                            }
                        } else {
                            if (auto e = ctx.beginError(bind.loc, core::errors::Infer::CastTypeMismatch)) {
                                e.setHeader("Argument does not have asserted type `{}`", castType.show(ctx));
                                e.addErrorSection(ty.explainGot(ctx, ownerLoc));
                                e.addErrorSections(std::move(errorDetailsCollector));
                                core::TypeErrorDiagnostics::maybeAutocorrect(ctx, e, ctx.locAt(c.valueLoc), constr,
                                                                             castType, ty.type);
                            }
                        }
                    }
                } else if (!bind.value.isSynthetic()) {
                    // The bind.bind.variable check is to detect a T.bind call on self.
                    // Since T.bind has already been desugared to a T.cast, we can't check that directly.
                    // However, self = ... is not valid ruby syntax, so if the target of this binding is self,
                    // we know if actually came from a T.bind that was desugared to a T.cast
                    if (bind.bind.variable != cfg::LocalRef::selfVariable()) {
                        if (castType.isUntyped()) {
                            if (auto e = ctx.beginError(bind.loc, core::errors::Infer::InvalidCast)) {
                                e.setHeader("Please use `{}` to cast to `{}`", "T.unsafe", "T.untyped");
                                auto argLoc = core::Loc{ctx.file, c.valueLoc};
                                if (argLoc.exists()) {
                                    e.replaceWith("Replace with `T.unsafe`", ctx.locAt(bind.loc), "T.unsafe({})",
                                                  argLoc.source(ctx).value());
                                }
                            }
                        } else if (!ty.type.isUntyped() && core::Types::isSubType(ctx, ty.type, castType)) {
                            if (auto e = ctx.beginError(bind.loc, core::errors::Infer::InvalidCast)) {
                                e.setHeader("`{}` is useless because `{}` is already a subtype of `{}`", "T.cast",
                                            ty.type.show(ctx), castType.show(ctx));
                                e.addErrorSection(ty.explainGot(ctx, ownerLoc));
                                auto argLoc = ctx.locAt(c.valueLoc);
                                if (argLoc.exists()) {
                                    if (ctx.state.suggestUnsafe.has_value()) {
                                        e.replaceWith("Convert to `T.unsafe`", ctx.locAt(bind.loc), "{}({})",
                                                      ctx.state.suggestUnsafe.value(), argLoc.source(ctx).value());
                                    } else {
                                        e.replaceWith("Delete `T.cast`", ctx.locAt(bind.loc), "{}",
                                                      argLoc.source(ctx).value());
                                    }
                                }
                            }
                        }
                    }
                }
                if (c.cast == core::Names::let()) {
                    pinnedTypes[bind.bind.variable] = tp;
                }
            });

        ENFORCE(tp.type != nullptr, "Inferencer did not assign type: {}", bind.value.toString(ctx, inWhat));
        tp.type.sanityCheck(ctx);

        if (checkFullyDefined && !tp.type.isFullyDefined()) {
            if (auto e = ctx.beginError(bind.loc, core::errors::Infer::IncompleteType)) {
                e.setHeader("Expression does not have a fully-defined type (Did you reference another class's type "
                            "members?)");
                e.addErrorNote(
                    "Historically, users seeing this error has represented finding a bug in Sorbet\n"
                    "    (or at least finding a test case for which there could be a better error message).\n"
                    "    Consider searching for similar bugs at https://github.com/sorbet/sorbet/issues\n"
                    "    or reporting a new one.");
            }
            tp.type = core::Types::untypedUntracked();
        }
        ENFORCE(!tp.origins.empty(), "Inferencer did not assign location");

        if (!noLoopChecking && (bindMinLoops.pin != cfg::MinLoops::Pin::None || loopCount != bindMinLoops.level)) {
            auto pin = pinnedTypes.find(bind.bind.variable);
            const core::TypeAndOrigins &cur =
                (pin != pinnedTypes.end()) ? pin->second : getTypeAndOrigin(bind.bind.variable);

            // TODO(jez) What should we do about untyped code and pinning?
            core::ErrorSection::Collector errorDetailsCollector;
            bool asGoodAs = core::Types::isSubType(ctx, core::Types::dropLiteral(ctx, tp.type),
                                                   core::Types::dropLiteral(ctx, cur.type), errorDetailsCollector);

            {
                switch (bindMinLoops.pin) {
                    case cfg::MinLoops::Pin::Field:
                        if (!asGoodAs) {
                            if (auto e = ctx.beginError(bind.loc, core::errors::Infer::FieldReassignmentTypeMismatch)) {
                                e.setHeader("Expected `{}` but found `{}` for field", cur.type.show(ctx),
                                            tp.type.show(ctx));

                                // It would be nice to be able to actually show the name of the field in the error
                                // message, but we don't have a convenient way to compute this at the moment.
                                e.addErrorSection(cur.explainExpected(ctx, "field defined here", ownerLoc));
                                e.addErrorSection(tp.explainGot(ctx, ownerLoc));
                                e.addErrorSections(move(errorDetailsCollector));
                                auto replaceLoc = ctx.locAt(bind.loc);
                                // We are not processing a method call, so there is no constraint.
                                auto &constr = core::TypeConstraint::EmptyFrozenConstraint;
                                core::TypeErrorDiagnostics::maybeAutocorrect(ctx, e, replaceLoc, constr, cur.type,
                                                                             tp.type);
                            }
                            tp = cur;
                        }
                        break;
                    case cfg::MinLoops::Pin::Let:
                        if (pin == pinnedTypes.end()) {
                            // No `T.let` has pinned this variable on the path to this write yet, so check it
                            // like a write to a variable without a `T.let`.
                            if (loopCount != bindMinLoops.level) {
                                checkLoopTypeChange(ctx, inWhat, bind, tp, cur, asGoodAs, errorDetailsCollector,
                                                    ownerLoc);
                            }
                            break;
                        }

                        if (!asGoodAs) {
                            if (auto e = ctx.beginError(bind.loc, core::errors::Infer::PinnedVariableMismatch)) {
                                e.setHeader("Incompatible assignment to variable declared via `{}`: `{}` is not a "
                                            "subtype of `{}`",
                                            "let", tp.type.show(ctx), cur.type.show(ctx));
                                e.addErrorSections(move(errorDetailsCollector));
                            }
                            tp = cur;
                        }
                        break;
                    case cfg::MinLoops::Pin::None:
                        checkLoopTypeChange(ctx, inWhat, bind, tp, cur, asGoodAs, errorDetailsCollector, ownerLoc);
                        break;
                }
            }
        }
        setTypeAndOrigin(bind.bind.variable, tp);

        clearKnowledge(ctx, bind.bind.variable, knowledgeFilter);
        if (auto send = cfg::cast_instruction<cfg::Send>(bind.value)) {
            updateKnowledge(ctx, bind.bind.variable, ctx.locAt(bind.loc), send, knowledgeFilter);
        } else if (auto i = cfg::cast_instruction<cfg::Ident>(bind.value)) {
            propagateKnowledge(ctx, bind.bind.variable, i->what, knowledgeFilter);
        } else if (auto l = cfg::cast_instruction<cfg::LoadArg>(bind.value)) {
            const auto &argInfo = l->argument(ctx);
            if (argInfo.flags.isBlock && argInfo.type == nullptr && knowledgeFilter.isNeeded(bind.bind.variable)) {
                auto &whoKnows = getKnowledge(bind.bind.variable);
                // If we're in a context where we know that bind.bind.variable is falsy, we also
                // know it must be `nil`, because a `&blk` param can never be `false`
                whoKnows.falsy().addNoTypeTest(bind.bind.variable, typeTestsWithVar, bind.bind.variable,
                                               core::Types::falseClass());
            }
        }

        return move(tp.type);
    } catch (SorbetException &) {
        Exception::failInFuzzer();
        if (auto e = ctx.beginError(bind.loc, core::errors::Internal::InternalError)) {
            e.setHeader("Failed to type (backtrace is above)");
        }
        throw;
    }
}

void Environment::cloneFrom(const Environment &rhs) {
    this->isDead = rhs.isDead;
    this->_vars = rhs._vars;
    this->bb = rhs.bb;
    this->pinnedTypes = rhs.pinnedTypes;
    this->typeTestsWithVar.cloneFrom(rhs.typeTestsWithVar);
}

namespace {

core::TypeMemberRef extractAttachedClass(const core::GlobalState &gs, const core::TypePtr &type) {
    if (auto appliedType = core::cast_type<core::AppliedType>(type)) {
        auto attachedClass = appliedType->klass.data(gs)->findMember(gs, core::Names::Constants::AttachedClass());
        ENFORCE(attachedClass.exists(), "Indicates we should have reported a type syntax parsing error earlier");
        return attachedClass.asTypeMemberRef();
    }

    if (auto andType = core::cast_type<core::AndType>(type)) {
        auto left = extractAttachedClass(gs, andType->left);
        if (left.exists()) {
            // We can short circuit because we know that only one half of the AndType will have a
            // symbol with `AttachedClass`. If there were two, we would have had two whole
            // DispatchComponent--the only time we have an `AndType` that's the receiver but a
            // single `main.rebind`/`main.method` is when the `AndType::dispatchCall` only found a
            // valid dispatch target on one half of the intersection type.
            return left;
        }
        return extractAttachedClass(gs, andType->right);
    }

    ENFORCE(false, "Unexpected type, please add a test");
    return core::Symbols::noTypeMember();
}

} // namespace

core::TypeAndOrigins Environment::getTypeFromRebind(core::Context ctx, const core::DispatchComponent &main,
                                                    cfg::LocalRef fallback) {
    auto rebind = main.rebind;

    if (rebind.exists()) {
        core::TypeAndOrigins result;
        if (rebind == core::Symbols::MagicBindToSelfType()) {
            result.type = main.receiver;
        } else if (rebind == core::Symbols::MagicBindToAttachedClass()) {
            auto attachedClass = extractAttachedClass(ctx, main.receiver);
            ENFORCE_NO_TIMER(attachedClass.exists(), "MagicBindToAttachedClass rebind requires an AttachedClass");
            auto lambdaParam = core::cast_type<core::LambdaParam>(attachedClass.data(ctx)->resultType);
            result.type = lambdaParam->upperBound;
        } else {
            result.type = rebind.data(ctx)->externalType();
        }

        result.origins.emplace_back(main.rebindLoc);
        return result;
    } else {
        return getTypeAndOrigin(fallback);
    }
}

const TestedKnowledge &Environment::getKnowledge(cfg::LocalRef symbol, bool shouldFail) const {
    auto info = getRefInfo(symbol);
    if (!info.wasFound) {
        ENFORCE(!shouldFail, "Missing knowledge?");
    } else {
        info.knowledge.sanityCheck();
    }
    return info.knowledge;
}

void Environment::initializeBasicBlockArgs(const cfg::BasicBlock &bb) {
    // Every binding in the block writes at most one variable (via `setTypeAndOrigin`), so this is an upper
    // bound on the final size of `_vars`. Reserving it up front avoids rehashing the map repeatedly while
    // processing the block's bindings.
    _vars.reserve(bb.args.size() + bb.exprs.size());
    for (const cfg::VariableUseSite &arg : bb.args) {
        _vars[arg.variable].typeAndOrigins.type = nullptr;
    }
}

void Environment::setUninitializedVarsToNil(core::Context ctx, core::Loc origin) {
    for (auto &uninitialized : _vars) {
        if (uninitialized.second.typeAndOrigins.type == nullptr) {
            uninitialized.second.typeAndOrigins.type = core::Types::nilClass();
            uninitialized.second.typeAndOrigins.origins.emplace_back(origin);
        } else {
            uninitialized.second.typeAndOrigins.type.sanityCheck(ctx);
        }
    }
}

namespace {
core::TypeAndOrigins nilTypesWithOriginWithLoc(core::Loc loc) {
    return {core::Types::nilClass(), loc};
}
} // namespace

Environment::Environment(core::Loc ownerLoc) : uninitialized(nilTypesWithOriginWithLoc(ownerLoc)), ownerLoc(ownerLoc) {}

thread_local TestedKnowledge TestedKnowledge::empty;
} // namespace sorbet::infer
