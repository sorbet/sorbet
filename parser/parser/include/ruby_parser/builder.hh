#ifndef RUBY_PARSER_BUILDER_HH
#define RUBY_PARSER_BUILDER_HH

#include "node.hh"
#include <type_traits>
#include <vector>

namespace ruby_parser {

using SelfPtr = const void *;

struct node_list;
class token;

struct builder {
    NodePtr (*accessible)(SelfPtr builder, NodePtr node);
    NodePtr (*alias)(SelfPtr builder, const token *alias, NodePtr to, NodePtr from);
    NodePtr (*arg)(SelfPtr builder, const token *name);
    NodePtr (*args)(SelfPtr builder, const token *begin, node_list *args, const token *end, bool check_args);
    NodePtr (*array)(SelfPtr builder, const token *begin, node_list *elements, const token *end);
    NodePtr (*array_pattern)(SelfPtr builder, const token *begin, node_list *elements, const token *end);
    NodePtr (*assign)(SelfPtr builder, NodePtr lhs, const token *eql, NodePtr rhs);
    NodePtr (*assignable)(SelfPtr builder, NodePtr node);
    NodePtr (*associate)(SelfPtr builder, const token *begin, node_list *pairs, const token *end);
    NodePtr (*assoc_error)(SelfPtr builder, const token *label, const token *fcall);
    NodePtr (*attrAsgn)(SelfPtr builder, NodePtr receiver, const token *dot, const token *selector, bool masgn);
    NodePtr (*backRef)(SelfPtr builder, const token *tok);
    NodePtr (*begin)(SelfPtr builder, const token *begin, NodePtr body, const token *end);
    NodePtr (*beginBody)(SelfPtr builder, NodePtr body, node_list *rescueBodies, const token *elseTok, NodePtr else_,
                         const token *ensure_tok, NodePtr ensure);
    NodePtr (*beginKeyword)(SelfPtr builder, const token *begin, NodePtr body, const token *end);
    NodePtr (*binaryOp)(SelfPtr builder, NodePtr receiver, const token *oper, NodePtr arg);
    NodePtr (*block)(SelfPtr builder, NodePtr methodCall, const token *begin, NodePtr args, NodePtr body,
                     const token *end);
    NodePtr (*blockPass)(SelfPtr builder, const token *amper, NodePtr arg);
    NodePtr (*blockarg)(SelfPtr builder, const token *amper, const token *name);
    NodePtr (*callLambda)(SelfPtr builder, const token *lambda);
    NodePtr (*call_method)(SelfPtr builder, NodePtr receiver, const token *dot, const token *selector,
                           const token *lparen, node_list *args, const token *rparen);
    NodePtr (*call_method_error)(SelfPtr builder, NodePtr receiver, const token *dot);
    NodePtr (*case_)(SelfPtr builder, const token *case_, NodePtr expr, node_list *whenBodies, const token *elseTok,
                     NodePtr elseBody, const token *end);
    NodePtr (*case_error)(SelfPtr builder, const token *case_, NodePtr cond, const token *end);
    NodePtr (*case_match)(SelfPtr builder, const token *case_, NodePtr expr, node_list *inBodies, const token *elseTok,
                          NodePtr elseBody, const token *end);
    NodePtr (*character)(SelfPtr builder, const token *char_);
    NodePtr (*complex)(SelfPtr builder, const token *tok);
    NodePtr (*compstmt)(SelfPtr builder, node_list *node);
    NodePtr (*condition)(SelfPtr builder, const token *cond_tok, NodePtr cond, const token *then, NodePtr ifTrue,
                         const token *else_, NodePtr ifFalse, const token *end);
    NodePtr (*conditionMod)(SelfPtr builder, NodePtr ifTrue, NodePtr ifFalse, NodePtr cond);
    NodePtr (*const_)(SelfPtr builder, const token *name);
    NodePtr (*const_pattern)(SelfPtr builder, NodePtr const_, const token *begin, NodePtr pattern, const token *end);
    NodePtr (*constFetch)(SelfPtr builder, NodePtr scope, const token *colon, const token *name);
    NodePtr (*constFetchError)(SelfPtr builder, NodePtr scope, const token *colon);
    NodePtr (*constGlobal)(SelfPtr builder, const token *colon, const token *name);
    NodePtr (*constOpAssignable)(SelfPtr builder, NodePtr node);
    NodePtr (*cvar)(SelfPtr builder, const token *tok);
    NodePtr (*dedentString)(SelfPtr builder, NodePtr node, size_t dedentLevel);
    NodePtr (*def_class)(SelfPtr builder, const token *class_, NodePtr name, const token *lt_, NodePtr superclass,
                         NodePtr body, const token *end_);
    NodePtr (*defEndlessMethod)(SelfPtr builder, NodePtr defHead, NodePtr args, const token *equal, NodePtr body);
    NodePtr (*defEndlessSingleton)(SelfPtr builder, NodePtr defHead, NodePtr args, const token *equal, NodePtr body);
    NodePtr (*defMethod)(SelfPtr builder, NodePtr defHead, NodePtr args, NodePtr body, const token *end);
    NodePtr (*defModule)(SelfPtr builder, const token *module, NodePtr name, NodePtr body, const token *end_);
    NodePtr (*defnHead)(SelfPtr builder, const token *def, const token *name);
    NodePtr (*defnHeadError)(SelfPtr builder, const token *def);
    NodePtr (*def_sclass)(SelfPtr builder, const token *class_, const token *lshft_, NodePtr expr, NodePtr body,
                          const token *end_);
    NodePtr (*defsHead)(SelfPtr builder, const token *def, NodePtr definee, const token *dot, const token *name);
    NodePtr (*defsHeadError)(SelfPtr builder, const token *def, NodePtr definee, const token *dot);
    NodePtr (*defSingleton)(SelfPtr builder, NodePtr defHead, NodePtr args, NodePtr body, const token *end);
    NodePtr (*empty_else)(SelfPtr builder, const token *tok);
    NodePtr (*encodingLiteral)(SelfPtr builder, const token *tok);
    NodePtr (*error_node)(SelfPtr builder, size_t begin, size_t end);
    NodePtr (*false_)(SelfPtr builder, const token *tok);
    NodePtr (*find_pattern)(SelfPtr builder, const token *lbrack_t, node_list *elements, const token *rbrack_t);
    NodePtr (*fileLiteral)(SelfPtr builder, const token *tok);
    NodePtr (*float_)(SelfPtr builder, const token *tok);
    NodePtr (*floatComplex)(SelfPtr builder, const token *tok);
    NodePtr (*for_)(SelfPtr builder, const token *for_, NodePtr iterator, const token *in_, NodePtr iteratee,
                    const token *do_, NodePtr body, const token *end);
    NodePtr (*forward_arg)(SelfPtr builder, const token *begin, const token *dots, const token *end);
    NodePtr (*forwarded_args)(SelfPtr builder, const token *dots);
    NodePtr (*forwarded_restarg)(SelfPtr builder, const token *star);
    NodePtr (*forwarded_kwrestarg)(SelfPtr builder, const token *dstar);
    NodePtr (*gvar)(SelfPtr builder, const token *tok);
    NodePtr (*hash_pattern)(SelfPtr builder, const token *begin, node_list *kwargs, const token *end);
    NodePtr (*ident)(SelfPtr builder, const token *tok);
    NodePtr (*if_guard)(SelfPtr builder, const token *tok, NodePtr ifBody);
    NodePtr (*in_pattern)(SelfPtr builders, const token *tok, NodePtr pattern, NodePtr guard, const token *thenToken,
                          NodePtr body);
    NodePtr (*index)(SelfPtr builder, NodePtr receiver, const token *lbrack, node_list *indexes, const token *rbrack);
    NodePtr (*indexAsgn)(SelfPtr builder, NodePtr receiver, const token *lbrack, node_list *indexes,
                         const token *rbrack);
    NodePtr (*integer)(SelfPtr builder, const token *tok);
    NodePtr (*itparams)(SelfPtr builder, const token *tok, node_list *declaringNodes);
    NodePtr (*ivar)(SelfPtr builder, const token *tok);
    NodePtr (*keywordBreak)(SelfPtr builder, const token *keyword, const token *lparen, node_list *args,
                            const token *rparen);
    NodePtr (*keywordDefined)(SelfPtr builder, const token *keyword, const token *lparen, NodePtr arg,
                              const token *rparen);
    NodePtr (*keywordNext)(SelfPtr builder, const token *keyword, const token *lparen, node_list *args,
                           const token *rparen);
    NodePtr (*keywordRedo)(SelfPtr builder, const token *keyword);
    NodePtr (*keywordRetry)(SelfPtr builder, const token *keyword);
    NodePtr (*keywordReturn)(SelfPtr builder, const token *keyword, const token *lparen, node_list *args,
                             const token *rparen);
    NodePtr (*keywordSuper)(SelfPtr builder, const token *keyword, const token *lparen, node_list *args,
                            const token *rparen);
    NodePtr (*keywordYield)(SelfPtr builder, const token *keyword, const token *lparen, node_list *args,
                            const token *rparen);
    NodePtr (*keywordZsuper)(SelfPtr builder, const token *keyword);
    NodePtr (*kwarg)(SelfPtr builder, const token *name);
    NodePtr (*kwoptarg)(SelfPtr builder, const token *name, NodePtr value);
    NodePtr (*kwnilarg)(SelfPtr builder, NodePtr node);
    NodePtr (*kwrestarg)(SelfPtr builder, const token *dstar, const token *name);
    NodePtr (*kwsplat)(SelfPtr builder, const token *dstar, NodePtr arg);
    NodePtr (*line_literal)(SelfPtr builder, const token *tok);
    NodePtr (*logicalAnd)(SelfPtr builder, NodePtr lhs, const token *op, NodePtr rhs);
    NodePtr (*logicalOr)(SelfPtr builder, NodePtr lhs, const token *op, NodePtr rhs);
    NodePtr (*loopUntil)(SelfPtr builder, const token *keyword, NodePtr cond, const token *do_, NodePtr body,
                         const token *end);
    NodePtr (*loopUntil_mod)(SelfPtr builder, NodePtr body, NodePtr cond);
    NodePtr (*loop_while)(SelfPtr builder, const token *keyword, NodePtr cond, const token *do_, NodePtr body,
                          const token *end);
    NodePtr (*loop_while_mod)(SelfPtr builder, NodePtr body, NodePtr cond);
    NodePtr (*match_alt)(SelfPtr builder, NodePtr left, const token *pipe, NodePtr right);
    NodePtr (*match_as)(SelfPtr builder, NodePtr value, const token *assoc, NodePtr as);
    NodePtr (*match_label)(SelfPtr builder, NodePtr label);
    NodePtr (*match_pattern)(SelfPtr builder, NodePtr lhs, const token *tok, NodePtr rhs);
    NodePtr (*match_pattern_p)(SelfPtr builder, NodePtr lhs, const token *tok, NodePtr rhs);
    NodePtr (*match_nil_pattern)(SelfPtr builder, const token *dstar, const token *nil);
    NodePtr (*match_op)(SelfPtr builder, NodePtr receiver, const token *oper, NodePtr arg);
    NodePtr (*match_pair)(SelfPtr builder, NodePtr label, NodePtr value);
    NodePtr (*match_rest)(SelfPtr builder, const token *star, const token *name);
    NodePtr (*match_var)(SelfPtr builder, const token *name);
    NodePtr (*match_with_trailing_comma)(SelfPtr builder, NodePtr match);
    NodePtr (*multi_assign)(SelfPtr builder, NodePtr mlhs, NodePtr rhs);
    NodePtr (*multi_lhs)(SelfPtr builder, const token *begin, node_list *items, const token *end);
    NodePtr (*multi_lhs1)(SelfPtr builder, const token *begin, NodePtr item, const token *end);
    NodePtr (*nil)(SelfPtr builder, const token *tok);
    NodePtr (*not_op)(SelfPtr builder, const token *not_, const token *begin, NodePtr receiver, const token *end);
    NodePtr (*nth_ref)(SelfPtr builder, const token *tok);
    NodePtr (*numparams)(SelfPtr builder, const token *tok, node_list *declaringNodes);
    NodePtr (*numblock)(SelfPtr builder, NodePtr methodCall, const token *begin, NodePtr args, NodePtr body,
                        const token *end);
    NodePtr (*op_assign)(SelfPtr builder, NodePtr lhs, const token *op, NodePtr rhs);
    NodePtr (*optarg)(SelfPtr builder, const token *name, const token *eql, NodePtr value);
    NodePtr (*p_ident)(SelfPtr builder, const token *tok);
    NodePtr (*pair)(SelfPtr builder, NodePtr key, const token *assoc, NodePtr value);
    NodePtr (*pair_keyword)(SelfPtr builder, const token *key, NodePtr value);
    NodePtr (*pair_label)(SelfPtr builder, const token *key);
    NodePtr (*pair_quoted)(SelfPtr builder, const token *begin, node_list *parts, const token *end, NodePtr value);
    NodePtr (*pin)(SelfPtr builder, const token *tok, NodePtr var);
    NodePtr (*postexe)(SelfPtr builder, const token *begin, NodePtr node, const token *rbrace);
    NodePtr (*preexe)(SelfPtr builder, const token *begin, NodePtr node, const token *rbrace);
    NodePtr (*procarg0)(SelfPtr builder, NodePtr arg);
    NodePtr (*range_exclusive)(SelfPtr builder, NodePtr lhs, const token *oper, NodePtr rhs);
    NodePtr (*range_inclusive)(SelfPtr builder, NodePtr lhs, const token *oper, NodePtr rhs);
    NodePtr (*rational)(SelfPtr builder, const token *tok);
    NodePtr (*regexp_compose)(SelfPtr builder, const token *begin, node_list *parts, const token *end, NodePtr options);
    NodePtr (*regexp_options)(SelfPtr builder, const token *regopt);
    NodePtr (*rescue_body)(SelfPtr builder, const token *rescue, NodePtr excList, const token *assoc, NodePtr excVar,
                           const token *then, NodePtr body);
    NodePtr (*restarg)(SelfPtr builder, const token *star, const token *name);
    NodePtr (*implicit_restarg)(SelfPtr builder, const token *trailingComma);
    NodePtr (*self_)(SelfPtr builder, const token *tok);
    NodePtr (*shadowarg)(SelfPtr builder, const token *name);
    NodePtr (*splat)(SelfPtr builder, const token *star, NodePtr arg);
    NodePtr (*splat_mlhs)(SelfPtr builder, const token *star, NodePtr arg);
    NodePtr (*string)(SelfPtr builder, const token *string_);
    NodePtr (*string_compose)(SelfPtr builder, const token *begin, node_list *parts, const token *end);
    NodePtr (*string_internal)(SelfPtr builder, const token *string_);
    NodePtr (*symbol)(SelfPtr builder, const token *symbol);
    NodePtr (*symbol_compose)(SelfPtr builder, const token *begin, node_list *parts, const token *end);
    NodePtr (*symbol_internal)(SelfPtr builder, const token *symbol);
    NodePtr (*symbols_compose)(SelfPtr builder, const token *begin, node_list *parts, const token *end);
    NodePtr (*ternary)(SelfPtr builder, NodePtr cond, const token *question, NodePtr ifTrue, const token *colon,
                       NodePtr ifFalse);
    NodePtr (*true_)(SelfPtr builder, const token *tok);
    NodePtr (*truncateBodyStmt)(SelfPtr builder, NodePtr body, const token *truncateTok);
    NodePtr (*unary_op)(SelfPtr builder, const token *oper, NodePtr receiver);
    NodePtr (*undefMethod)(SelfPtr builder, const token *undef, node_list *name_list);
    NodePtr (*unless_guard)(SelfPtr builder, const token *unlessGuard, NodePtr unlessBody);
    NodePtr (*when)(SelfPtr builder, const token *when, node_list *patterns, const token *then, NodePtr body);
    NodePtr (*word)(SelfPtr builder, node_list *parts);
    NodePtr (*words_compose)(SelfPtr builder, const token *begin, node_list *parts, const token *end);
    NodePtr (*xstring_compose)(SelfPtr builder, const token *begin, node_list *parts, const token *end);
};

static_assert(std::is_trivial_v<builder> && std::is_standard_layout_v<builder>, "`builder` must be a POD type");

} // namespace ruby_parser

#endif
