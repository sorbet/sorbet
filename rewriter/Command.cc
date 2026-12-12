#include "rewriter/Command.h"
#include "ast/Helpers.h"
#include "ast/ast.h"
#include "core/Context.h"
#include "core/Names.h"
#include "core/core.h"
#include "core/errors/rewriter.h"
#include "rewriter/rewriter.h"
#include "rewriter/util/Util.h"

using namespace std;

namespace sorbet::rewriter {

namespace {

bool isCommand(const ast::ClassDef *klass) {
    if (klass->flags.kind != ast::ClassDef::Kind::Class || klass->ancestors.empty()) {
        return false;
    }

    static constexpr core::NameRef opusCommand[] = {
        core::Names::Constants::Opus(),
        core::Names::Constants::Command(),
    };
    return ASTUtil::isRootScopedSyntacticConstant(klass->ancestors.front(), opusCommand);
}

bool allowedSingletonMethod(core::NameRef name) {
    switch (name.rawId()) {
        case core::Names::configureCommand().rawId():
        case core::Names::loggingDisabled_p().rawId():
            return true;
        default:
            return false;
    }
}

} // namespace

void Command::run(core::MutableContext ctx, ast::ClassDef *klass) {
    if (ctx.state.cacheSensitiveOptions.runningUnderAutogen) {
        return;
    }

    if (!isCommand(klass)) {
        return;
    }

    int i = 0;
    ast::MethodDef *call = nullptr; // TODO: why is this called "call" not "def"?
    ast::ExpressionPtr *callptr = nullptr;
    auto instanceMethods = InlinedVector<pair<core::NameRef, core::LocOffsets>, 4>();

    for (auto &stat : klass->rhs) {
        auto mdef = ast::cast_tree<ast::MethodDef>(stat);
        if (mdef == nullptr) {
            continue;
        }

        if (mdef->flags.isSelfMethod && !allowedSingletonMethod(mdef->name)) {
            if (auto e = ctx.beginIndexerError(mdef->declLoc, core::errors::Rewriter::CommandSingletonMethod)) {
                e.setHeader("Commands must only define instance methods, but `{}` is a singleton class method",
                            mdef->name.show(ctx));
                if (mdef->name == core::Names::call()) {
                    auto expected = "def self.call"sv;
                    auto replaceLoc = ctx.locAt(mdef->declLoc).adjustLen(ctx, 0, expected.size());
                    if (replaceLoc.source(ctx) == expected) {
                        e.replaceWith("Convert to instance method", replaceLoc, "def call");
                    }
                    e.addErrorNote("Define `{}` as an instance method in a Command; "
                                   "it will be callable as a singleton class method",
                                   mdef->name.show(ctx));
                }
            }
            continue;
        }

        if (mdef->name == core::Names::call()) {
            i = &stat - &klass->rhs.front();
            call = mdef;
            callptr = &stat;
        }

        instanceMethods.push_back(pair(mdef->name, mdef->loc.copyWithZeroLength()));
    }

    // If we didn't find a `call` method, or if it was the first statement (and
    // thus couldn't have a `sig`)
    if (call != nullptr && i != 0) {
        // Heuristic: Does the previous node look like a `sig`? Check that it's a
        // Send node and so is its receiver.
        //
        // This could in principle be `resolver::TypeSyntax::isSig`, but we don't
        // want to depend on the internals of the resolver, or accidentally rely on
        // passes that happen between here and the resolver.
        auto sig = ast::cast_tree<ast::Send>(klass->rhs[i - 1]);
        if (sig == nullptr || sig->fun != core::Names::sig()) {
            return;
        }

        ast::MethodDef::PARAMS_store newParams;
        newParams.reserve(call->params.size());
        for (auto &param : call->params) {
            newParams.emplace_back(param.deepCopy());
        }

        // This method is only for type checking. It doesn't actually exist at runtime, and instead all
        // Opus::Command subclasses inherit the `self.call` method from `Opus::Command` directly.
        ast::MethodDef::Flags flags;
        flags.isSelfMethod = true;
        flags.discardDef = true;
        auto selfCall = ast::MK::SyntheticMethod(call->loc, call->declLoc, call->name, std::move(newParams),
                                                 ast::MK::RaiseTypedUnimplemented(call->declLoc), flags);

        // We are now in the weird situation where we have an actual method that
        // the user has written, but we have a synthetic method that lives at the
        // same location.  If we try to find all references from the actual
        // method, there are no calls to it, which will frustrate the user.  Erase
        // the location(s) on the non-synthetic method so that LSP only sees the
        // synthetic method.
        auto hiddenCall = ast::MK::Method(call->loc.copyWithZeroLength(), call->declLoc.copyWithZeroLength(),
                                          call->name, std::move(call->params), std::move(call->rhs), call->flags);

        // We need to make sure we assign into `callptr` prior to inserting into
        // `klass->rhs`, otherwise our pointer might not be live anymore.
        *callptr = std::move(hiddenCall);

        klass->rhs.insert(klass->rhs.begin() + i + 1, sig->deepCopy());
        klass->rhs.insert(klass->rhs.begin() + i + 2, std::move(selfCall));
    }

    if (!instanceMethods.empty()) {
        ast::Send::ARGS_store args;
        args.reserve(instanceMethods.size());
        for (auto [name, loc] : instanceMethods) {
            args.push_back(ast::MK::Symbol(loc, name));
        }

        ast::Send::Flags flags;
        flags.isPrivateOk = true;
        auto hiddenPrivate =
            ast::MK::Send(klass->loc.copyWithZeroLength(), ast::MK::Self(klass->loc), core::Names::private_(),
                          klass->loc.copyWithZeroLength(), instanceMethods.size(), std::move(args), flags);

        klass->rhs.push_back(std::move(hiddenPrivate));
    }
}

}; // namespace sorbet::rewriter
