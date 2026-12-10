#ifndef SORBET_AST_BEHAVIOR_HELPERS_H
#define SORBET_AST_BEHAVIOR_HELPERS_H

#include "ast/Trees.h"

namespace sorbet::ast {

class BehaviorHelpers final {
public:
    // Recursively check if all children of an expression are EmptyTree's or InsSeq's that only contain EmptyTree's,
    // counting `include` and `extend` sends as empty.
    static bool checkEmptyDeep(const ExpressionPtr &);

    // Does a statement in the body of a class/module definition define "behavior"? A class
    // definition that only serves as a namespace for inner-definitions is not considered to have
    // behavior.
    //
    // module A
    //   CONST = true <-- Behavior on A::CONST (not A)
    //   module B
    //     def m; end <-- Behavior in A::B
    //   end
    // end
    //
    // Nested classes and modules (but not `class << self`), constant assignments, `include`,
    // `extend` and literals don't count, and neither do sends and method definitions marked
    // `isRewriterSynthesized`. Groups of statements count if any statement in them does.
    static bool statementDefinesBehavior(const ExpressionPtr &stat);

    // Whether any statement in `rhs`, a class/module body, defines behavior.
    static bool checkBodyDefinesBehavior(const ClassDef::RHS_store &rhs);

    // Whether `klass`'s body defines behavior, or `klass` has a resolved ancestor. Ancestors only
    // count once namer and resolver have turned them into `ConstantLit`s with an `original`.
    static bool checkClassDefinesBehavior(const ast::ClassDef &klass);
};

} // namespace sorbet::ast

#endif // SORBET_AST_BEHAVIOR_HELPERS_H
