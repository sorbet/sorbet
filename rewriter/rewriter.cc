#include "rewriter/rewriter.h"
#include "ast/treemap/treemap.h"
#include "ast/verifier/verifier.h"
#include "common/typecase.h"
#include "main/pipeline/semantic_extension/SemanticExtension.h"
#include "rewriter/AttrReader.h"
#include "rewriter/ClassNew.h"
#include "rewriter/Cleanup.h"
#include "rewriter/Command.h"
#include "rewriter/Concern.h"
#include "rewriter/ConstantAssumeType.h"
#include "rewriter/DSLBuilder.h"
#include "rewriter/Data.h"
#include "rewriter/DefDelegator.h"
#include "rewriter/Delegate.h"
#include "rewriter/Flatfiles.h"
#include "rewriter/Flatten.h"
#include "rewriter/HasAttachedClass.h"
#include "rewriter/Initializer.h"
#include "rewriter/Mattr.h"
#include "rewriter/Minitest.h"
#include "rewriter/MixinEncryptedProp.h"
#include "rewriter/ModuleFunction.h"
#include "rewriter/PackageSpec.h"
#include "rewriter/Prop.h"
#include "rewriter/Rails.h"
#include "rewriter/Struct.h"
#include "rewriter/TEnum.h"
#include "rewriter/TestCase.h"
#include "rewriter/TypeAssertion.h"
#include "rewriter/TypeMembers.h"

using namespace std;

namespace sorbet::rewriter {

class Rewriterer {
    friend class Rewriter;

public:
    // Rewriters that synthesize a class from a block run before the walk descends, so the new class is visited too.
    void preTransformClassDef(core::MutableContext ctx, ast::ExpressionPtr &tree) {
        auto classDef = ast::cast_tree<ast::ClassDef>(tree);

        Concern::run(ctx, classDef);

        UnorderedMap<void *, vector<ast::ExpressionPtr>> replaceNodes;
        for (auto &stat : classDef->rhs) {
            auto assign = ast::cast_tree<ast::Assign>(stat);
            if (assign == nullptr) {
                continue;
            }

            auto nodes = Struct::run(ctx, assign);
            if (nodes.empty()) {
                nodes = Data::run(ctx, assign);
            }
            if (nodes.empty()) {
                nodes = ClassNew::run(ctx, assign);
            }
            if (!nodes.empty()) {
                replaceNodes[stat.get()] = std::move(nodes);
            }
        }
        if (replaceNodes.empty()) {
            return;
        }

        auto oldRHS = std::move(classDef->rhs);
        classDef->rhs.clear();
        classDef->rhs.reserve(oldRHS.size());
        for (auto &stat : oldRHS) {
            auto replacement = replaceNodes.find(stat.get());
            if (replacement == replaceNodes.end()) {
                classDef->rhs.emplace_back(std::move(stat));
            } else {
                for (auto &newNode : replacement->second) {
                    classDef->rhs.emplace_back(std::move(newNode));
                }
            }
        }
    }

    void postTransformClassDef(core::MutableContext ctx, ast::ExpressionPtr &tree) {
        auto classDef = ast::cast_tree<ast::ClassDef>(tree);

        auto isClass = classDef->flags.kind == ast::ClassDef::Kind::Class;

        Command::run(ctx, classDef);
        Rails::run(ctx, classDef);
        TEnum::run(ctx, classDef);
        Flatfiles::run(ctx, classDef);
        Prop::run(ctx, classDef);
        TypeMembers::run(ctx, classDef);
        TestCase::run(ctx, classDef);

        PackageSpec::run(ctx, classDef);

        for (auto &extension : ctx.state.semanticExtensions) {
            extension->run(ctx, classDef);
        }

        ast::ExpressionPtr *prevStat = nullptr;
        UnorderedMap<void *, vector<ast::ExpressionPtr>> replaceNodes;
        UnorderedMap<void *, vector<ast::ExpressionPtr>> insertNodes;
        for (auto &stat : classDef->rhs) {
            typecase(
                stat,
                [&](ast::Assign &assign) {
                    // `Class.new` assignments were already rewritten in `preTransformClassDef`, so they can't overlap.
                    ConstantAssumeType::run(ctx, &assign, classDef->symbol == core::Symbols::root());
                },

                [&](ast::Send &send) {
                    vector<ast::ExpressionPtr> nodes;

                    nodes = MixinEncryptedProp::run(ctx, &send);
                    if (!nodes.empty()) {
                        insertNodes[stat.get()] = std::move(nodes);
                        return;
                    }

                    nodes = Minitest::run(ctx, isClass, &send);
                    if (!nodes.empty()) {
                        replaceNodes[stat.get()] = move(nodes);
                        return;
                    }

                    nodes = DSLBuilder::run(ctx, &send);
                    if (!nodes.empty()) {
                        replaceNodes[stat.get()] = std::move(nodes);
                        return;
                    }

                    nodes = DefDelegator::run(ctx, &send);
                    if (!nodes.empty()) {
                        replaceNodes[stat.get()] = std::move(nodes);
                        return;
                    }

                    nodes = Delegate::run(ctx, &send);
                    if (!nodes.empty()) {
                        replaceNodes[stat.get()] = std::move(nodes);
                        return;
                    }

                    // This one is different: it gets an extra prevStat argument.
                    nodes = AttrReader::run(ctx, &send, prevStat);
                    if (!nodes.empty()) {
                        replaceNodes[stat.get()] = std::move(nodes);
                        return;
                    }

                    // This one is also a little different: it gets the ClassDef kind
                    nodes = Mattr::run(ctx, &send, classDef->flags.kind);
                    if (!nodes.empty()) {
                        replaceNodes[stat.get()] = std::move(nodes);
                        return;
                    }

                    // This one is also a little different: it gets the ClassDef kind
                    nodes = HasAttachedClass::run(ctx, isClass, &send);
                    if (!nodes.empty()) {
                        replaceNodes[stat.get()] = std::move(nodes);
                        return;
                    }
                },

                [&](ast::MethodDef &mdef) { Initializer::run(ctx, &mdef, prevStat); },

                [&](const ast::ExpressionPtr &e) {});

            prevStat = &stat;
        }
        if (replaceNodes.empty() && insertNodes.empty()) {
            ModuleFunction::run(ctx, classDef);
            return;
        }

        auto oldRHS = std::move(classDef->rhs);
        classDef->rhs.clear();
        classDef->rhs.reserve(oldRHS.size());

        for (auto &stat : oldRHS) {
            auto replacement = replaceNodes.find(stat.get());
            auto insertion = insertNodes.find(stat.get());
            ENFORCE(replacement == replaceNodes.end() || insertion == insertNodes.end(),
                    "the same statement shouldn't be in both replaceNodes and insertNodes");
            if (replacement == replaceNodes.end()) {
                // Keep the original statement
                classDef->rhs.emplace_back(std::move(stat));

                if (insertion != insertNodes.end()) {
                    // Also add the nodes in insertNodes[stat]
                    for (auto &newNode : insertion->second) {
                        classDef->rhs.emplace_back(std::move(newNode));
                    }
                }
            } else {
                // Replace the original with the nodes in replaceNodes[stat]
                for (auto &newNode : replacement->second) {
                    classDef->rhs.emplace_back(std::move(newNode));
                }
            }
        }
        ModuleFunction::run(ctx, classDef);
    }

    // NOTE: this case differs from the `Send` typecase branch in `postTransformClassDef` above, as it will apply to all
    // sends, not just those that are present in the RHS of a `ClassDef`.
    void postTransformSend(core::MutableContext ctx, ast::ExpressionPtr &tree) {
        auto send = ast::cast_tree<ast::Send>(tree);

        if (ClassNew::run(ctx, send)) {
            return;
        }

        if (auto expr = TypeAssertion::run(ctx, send)) {
            tree = std::move(expr);
            return;
        }
    }

private:
    Rewriterer() = default;
};

ast::ExpressionPtr Rewriter::run(core::MutableContext ctx, ast::ExpressionPtr tree) {
    auto ast = std::move(tree);

    Rewriterer rewriter;

    ast::TreeWalk::apply(ctx, rewriter, ast);
    // This AST flattening pass requires that we mutate the AST in a way that our previous DSL passes were not designed
    // around, which is why it runs all at once and is not expressed as a `patch` method like the other DSL passes. This
    // is a rare case: in general, we should *not* add new DSL passes here.
    auto flattened = Flatten::run(ctx, std::move(ast));
    auto cleaned = Cleanup::run(ctx, std::move(flattened));
    auto verifiedResult = ast::Verifier::run(ctx, std::move(cleaned));
    return verifiedResult;
}

}; // namespace sorbet::rewriter
