#include "parser/Builder.h"
#include "absl/strings/str_split.h"
#include "common/common.h"
#include "common/typecase.h"
#include "core/Names.h"
#include "core/errors/parser.h"
#include "parser/Dedenter.h"
#include "parser/parser.h"

#include "ruby_parser/builder.hh"
#include "ruby_parser/diagnostic.hh"

#include "absl/algorithm/container.h"
#include <algorithm>
#include <regex>
#include <typeinfo>

using ruby_parser::node_list;
using ruby_parser::NodePtr;
using ruby_parser::SelfPtr;
using ruby_parser::token;

using sorbet::core::GlobalState;
using std::make_unique;
using std::string;
using std::string_view;
using std::type_info;
using std::unique_ptr;
using std::vector;

namespace {
// All nodes produced by this builder are Sorbet parse nodes.
unique_ptr<sorbet::parser::Node> takeNode(NodePtr node) {
    return unique_ptr<sorbet::parser::Node>(static_cast<sorbet::parser::Node *>(node.release()));
}

} // namespace

namespace sorbet::parser {

void Dedenter::update_state(string_view dedented_string) {
    if (!dedented_string.empty() && dedented_string.back() == '\n') {
        at_line_begin = true;
        spacesToRemove = dedentLevel;
    } else {
        at_line_begin = false;
    }
}

std::optional<string> Dedenter::dedent(string_view str) {
    // The common case is strings that:
    // - do not have embedded newlines; and
    // - do not require dedenting.
    // Detecting such cases enables us to skip re-allocating the string.
    const bool has_newline = str.find("\\\n") != string::npos;
    if (!has_newline) {
        if (!at_line_begin || (!str.empty() && (str[0] != ' ' && str[0] != '\t'))) {
            update_state(str);
            return std::nullopt;
        }
    }

    string out;
    vector<string_view> lines = absl::StrSplit(str, "\\\n");
    if (!at_line_begin && !lines.empty()) {
        out.append(lines[0]);
        if (lines.size() > 1) {
            out.push_back('\n');
        }
        lines.erase(lines.begin());
    }

    for (auto line : lines) {
        spacesToRemove = dedentLevel;

        for (auto ch : line) {
            if (spacesToRemove > 0) {
                switch (ch) {
                    case ' ':
                        spacesToRemove--;
                        break;
                    case '\t': {
                        int indent = dedentLevel - spacesToRemove;
                        int delta = 8 - indent % 8;
                        if (delta > spacesToRemove) {
                            // Prevent against underflow on unsigned integer.
                            // In this case, the tab doesn't get chomped.
                            out.push_back(ch);
                            spacesToRemove = 0;
                        } else {
                            spacesToRemove -= delta;
                        }
                        break;
                    }
                    default:
                        // String does not have anymore whitespace left to remove.
                        out.push_back(ch);
                        spacesToRemove = 0;
                }
            } else {
                out.push_back(ch);
            }
        }
    }

    update_state(out);
    return std::move(out);
}

class Builder::Impl {
public:
    Impl(GlobalState &gs, core::FileRef file) : gs_(gs), file_(file) {
        this->maxOff_ = file.data(gs).sourceSize();
    }

    GlobalState &gs_;
    core::FileRef file_;
    uint32_t maxOff_;
    ruby_parser::base_driver *driver_;

    uint32_t clamp(uint32_t off) {
        return std::min(off, maxOff_);
    }

    core::LocOffsets locOffset(const size_t start, const size_t end) {
        return core::LocOffsets{clamp((uint32_t)start), clamp((uint32_t)end)};
    }

    core::LocOffsets tokLoc(const token *tok) {
        return locOffset(tok->start(), tok->end());
    }

    core::LocOffsets maybe_loc(unique_ptr<Node> &node) {
        if (node == nullptr) {
            return core::LocOffsets::none();
        }
        return node->loc;
    }

    core::LocOffsets tokLoc(const token *begin, const token *end) {
        return locOffset(begin->start(), end->end());
    }

    core::LocOffsets collectionLoc(const token *begin, sorbet::parser::NodeVec &elts, const token *end) {
        if (begin != nullptr) {
            ENFORCE(end != nullptr);
            return tokLoc(begin, end);
        }
        ENFORCE(end == nullptr);
        if (elts.empty()) {
            return core::LocOffsets::none();
        }
        return elts.front()->loc.join(elts.back()->loc);
    }

    core::LocOffsets collectionLoc(sorbet::parser::NodeVec &elts) {
        return collectionLoc(nullptr, elts, nullptr);
    }

    unique_ptr<Node> transformCondition(unique_ptr<Node> cond) {
        if (auto *b = parser::cast_node<Begin>(cond.get())) {
            if (b->stmts.size() == 1) {
                b->stmts[0] = transformCondition(std::move(b->stmts[0]));
            }
        } else if (auto *a = parser::cast_node<And>(cond.get())) {
            a->left = transformCondition(std::move(a->left));
            a->right = transformCondition(std::move(a->right));
        } else if (auto *o = parser::cast_node<Or>(cond.get())) {
            o->left = transformCondition(std::move(o->left));
            o->right = transformCondition(std::move(o->right));
        } else if (auto *ir = parser::cast_node<IRange>(cond.get())) {
            return make_unique<IFlipflop>(ir->loc, transformCondition(std::move(ir->from)),
                                          transformCondition(std::move(ir->to)));
        } else if (auto *er = parser::cast_node<ERange>(cond.get())) {
            return make_unique<EFlipflop>(er->loc, transformCondition(std::move(er->from)),
                                          transformCondition(std::move(er->to)));
        } else if (auto *re = parser::cast_node<Regexp>(cond.get())) {
            return make_unique<MatchCurLine>(re->loc, std::move(cond));
        }
        return cond;
    }

    // Record a diagnostic error, and set internal state that will emit an `error` token on the next DIAGCHECK.
    // Use this function if there's no reasonable tree that can be returned, as it will trigger the parser to
    // throw away arbitrary amounts of the input tree, potentially leading to LSP taking the slow path unnecessarily.
    void error_without_recovery(ruby_parser::dclass err, core::LocOffsets loc, std::string data = "") {
        driver_->external_diagnostic(ruby_parser::dlevel::ERROR, err, loc.beginPos(), loc.endPos(), data);
    }

    // Record a diagnostic only, don't modify any internal state that could cause the tree to be discarded.
    void error(ruby_parser::dclass err, core::LocOffsets loc, std::string data = "") {
        auto range = ruby_parser::diagnostic::range(loc.beginPos(), loc.endPos());
        driver_->diagnostics.emplace_back(ruby_parser::dlevel::ERROR, err, std::move(range), data);
    }

    /* Begin callback methods */

    unique_ptr<Node> accessible(unique_ptr<Node> node) {
        if (auto *id = parser::cast_node<Ident>(node.get())) {
            ENFORCE(id->name.kind() == core::NameKind::UTF8);
            // Because of the above enforce, we can use shortName here instead of show.
            auto name_str = id->name.shortName(gs_);

            // Check for special identifier characters first
            auto last_char = name_str.back();
            if (last_char == '?' || last_char == '!') {
                error(ruby_parser::dclass::InvalidIdToGet, id->loc, std::string(name_str));
            }

            bool isItParam = id->name == core::Names::it();

            // For 'it' parameter: check if already declared FIRST (soft keyword behavior)
            // If 'it' is a local variable OR parameter in current scope, use it
            // But if it's only from an outer block parameter, allow creating new parameter
            if (isItParam && driver_->lex.is_declared(name_str)) {
                // Check if 'it' is from current scope (parameter or local var) vs outer block parameter
                bool isFromCurrentScope = driver_->numparam_stack.seen_it_param();
                bool isFromOuterBlockParam = driver_->numparam_stack.seen_it_param_in_outer_scope();

                // Use existing variable if it's from current scope OR if it's a local variable (not just outer block
                // param)
                if (isFromCurrentScope || !isFromOuterBlockParam) {
                    if (!hasCircularArgumentReferences(node.get(), name_str)) {
                        return make_unique<LVar>(node->loc, id->name);
                    } else {
                        return error_node(node->loc.beginPos(), node->loc.endPos());
                    }
                }
                // Otherwise, fall through to create new parameter (nested block shadowing)
            }

            if (isNumberedParameterName(name_str) && driver_->lex.context.allowNumparams) {
                if (driver_->numparam_stack.seen_ordinary_params()) {
                    error(ruby_parser::dclass::NumberedParamWithOrdinaryParam, id->loc);
                }

                // Check if 'it' parameter is already used
                if (driver_->numparam_stack.seen_it_param()) {
                    error(ruby_parser::dclass::NumberedParamWithItParam, id->loc);
                }

                auto raw_numparam_stack = driver_->numparam_stack.stackCopy();

                // ignore current block scope
                // (the stack can be empty after error recovery leaves a block without its closing token)
                if (!raw_numparam_stack.empty()) {
                    raw_numparam_stack.pop_back();
                }

                std::reverse(raw_numparam_stack.begin(), raw_numparam_stack.end());
                for (auto outer_scope : raw_numparam_stack) {
                    if (outer_scope.staticContext) {
                        // Found an outer scope that can't have numparams
                        // like def, class, etc.
                        break;
                    } else {
                        auto outer_scope_has_numparams = outer_scope.max > 0;

                        if (outer_scope_has_numparams) {
                            error(ruby_parser::dclass::NumparamUsedInOuterScope, node->loc);
                        } else {
                            // for now it's ok, but an outer scope can also be a block
                            // like proc { _1; proc { proc { proc { _2}}}}
                            // with numparams, so we need to continue
                        }
                    }
                }

                driver_->lex.declare(name_str);
                auto intro = make_unique<LVar>(node->loc, id->name);
                auto decls = driver_->alloc.node_list();
                decls->emplace_back(std::move(intro));
                driver_->numparam_stack.regis(name_str[1] - '0', std::move(decls));
            } else if (isItParam && driver_->lex.context.allowNumparams && !driver_->numparam_stack.seen_it_param()) {
                // Handle 'it' parameter (Ruby 3.4+) - allow in nested blocks, but not duplicate in same scope
                if (driver_->numparam_stack.seen_ordinary_params()) {
                    error(ruby_parser::dclass::ItParamWithOrdinaryParam, id->loc);
                }

                // Check if numbered parameters (_1, _2, etc.) are already used
                if (driver_->numparam_stack.seen_numparams() && !driver_->numparam_stack.seen_it_param()) {
                    error(ruby_parser::dclass::ItParamWithNumberedParam, id->loc);
                }

                // Unlike _1, 'it' is allowed in nested blocks - don't check outer scopes

                driver_->lex.declare(name_str);
                auto intro = make_unique<LVar>(node->loc, id->name);
                auto decls = driver_->alloc.node_list();
                decls->emplace_back(std::move(intro));
                // Register 'it' as implicit parameter 1
                driver_->numparam_stack.regis(1, std::move(decls));
                // Mark that 'it' is being used in this scope
                driver_->numparam_stack.set_it_param();
            }

            if (driver_->lex.is_declared(name_str)) {
                if (!hasCircularArgumentReferences(node.get(), name_str)) {
                    return make_unique<LVar>(node->loc, id->name);
                } else {
                    return error_node(node->loc.beginPos(), node->loc.endPos());
                }
            } else {
                return make_unique<Send>(node->loc, nullptr, id->name, node->loc, sorbet::parser::NodeVec());
            }
        }
        return node;
    }

    unique_ptr<Node> alias(const token *alias, unique_ptr<Node> to, unique_ptr<Node> from) {
        return make_unique<Alias>(tokLoc(alias).join(from->loc), std::move(to), std::move(from));
    }

    unique_ptr<Node> arg(const token *name) {
        core::LocOffsets loc = tokLoc(name);
        checkReservedForNumberedParameters(name->asString(), loc);

        return make_unique<Param>(loc, gs_.enterNameUTF8(name->view()));
    }

    unique_ptr<Node> args(const token *begin, sorbet::parser::NodeVec args, const token *end, bool check_args) {
        if (check_args) {
            UnorderedMap<core::NameRef, core::LocOffsets> map;
            checkDuplicateParams(args, map);
        }

        if (begin == nullptr && args.empty() && end == nullptr) {
            return nullptr;
        }
        validateNoForwardArgAfterRestParam(args);

        return make_unique<Params>(collectionLoc(begin, args, end), std::move(args));
    }

    void validateNoForwardArgAfterRestParam(const sorbet::parser::NodeVec &args) {
        bool restParam = false;
        bool forwardArg = false;
        for (auto &arg : args) {
            if (parser::isa_node<RestParam>(arg.get())) {
                restParam = true;
            } else if (parser::isa_node<ForwardArg>(arg.get())) {
                forwardArg = true;
            }
        }
        if (forwardArg && restParam) {
            error(ruby_parser::dclass::ForwardArgAfterRestArg, args[0].get()->loc);
        }
    }

    unique_ptr<Node> array(const token *begin, sorbet::parser::NodeVec elements, const token *end) {
        return make_unique<Array>(collectionLoc(begin, elements, end), std::move(elements));
    }

    unique_ptr<Node> array_pattern(const token *begin, sorbet::parser::NodeVec elements, const token *end) {
        auto trailingComma = false;

        sorbet::parser::NodeVec res;
        for (auto &elem : elements) {
            if (auto *trailing = parser::cast_node<MatchWithTrailingComma>(elem.get())) {
                trailingComma = true;
                res.emplace_back(std::move(trailing->match));
            } else {
                trailingComma = false;
                res.emplace_back(std::move(elem));
            }
        }

        auto loc = collectionLoc(res);
        if (begin != nullptr) {
            loc = tokLoc(begin).join(loc);
        }
        if (end != nullptr) {
            loc = loc.join(tokLoc(end));
        }
        if (trailingComma) {
            return make_unique<ArrayPatternWithTail>(loc, std::move(res));
        } else {
            return make_unique<ArrayPattern>(loc, std::move(res));
        }
    }

    unique_ptr<Node> assign(unique_ptr<Node> lhs, const token *eql, unique_ptr<Node> rhs) {
        core::LocOffsets loc = lhs->loc.join(rhs->loc);

        if (auto *s = parser::cast_node<Send>(lhs.get())) {
            s->args.emplace_back(std::move(rhs));
            return make_unique<Send>(loc, std::move(s->receiver), s->method, s->methodLoc, std::move(s->args));
        } else if (auto *s = parser::cast_node<CSend>(lhs.get())) {
            s->args.emplace_back(std::move(rhs));
            return make_unique<CSend>(loc, std::move(s->receiver), s->method, s->methodLoc, std::move(s->args));
        } else {
            return make_unique<Assign>(loc, std::move(lhs), std::move(rhs));
        }
    }

    unique_ptr<Node> assignable(unique_ptr<Node> node) {
        if (auto *id = parser::cast_node<Ident>(node.get())) {
            auto name = id->name.shortName(gs_);
            checkAssignmentToNumberedParameters(name, id->loc);

            driver_->lex.declare(name);
            return make_unique<LVarLhs>(id->loc, id->name);
        } else if (auto *iv = parser::cast_node<IVar>(node.get())) {
            return make_unique<IVarLhs>(iv->loc, iv->name);
        } else if (auto *c = parser::cast_node<Const>(node.get())) {
            if (driver_->lex.context.inDef) {
                error(ruby_parser::dclass::DynamicConst, node->loc);
                // Error recovery: lie and say it was an assign to something else so that the parse can continue
                auto name = core::Names::dynamicConstAssign();
                driver_->lex.declare(name.shortName(gs_));
                return make_unique<LVarLhs>(c->loc, name);
            } else {
                return make_unique<ConstLhs>(c->loc, std::move(c->scope), c->name);
            }
        } else if (auto *cv = parser::cast_node<CVar>(node.get())) {
            return make_unique<CVarLhs>(cv->loc, cv->name);
        } else if (auto *gv = parser::cast_node<GVar>(node.get())) {
            return make_unique<GVarLhs>(gv->loc, gv->name);
        } else if (auto *mv = parser::cast_node<MatchVar>(node.get())) {
            auto name = mv->name.shortName(gs_);
            checkAssignmentToNumberedParameters(name, mv->loc);
            return node;
        } else if (parser::isa_node<Backref>(node.get()) || parser::isa_node<NthRef>(node.get())) {
            error_without_recovery(ruby_parser::dclass::BackrefAssignment, node->loc);
            return make_unique<Nil>(node->loc);
        } else {
            error_without_recovery(ruby_parser::dclass::InvalidAssignment, node->loc);
            return make_unique<Nil>(node->loc);
        }
    }

    static bool isKeywordHashElement(sorbet::parser::Node *nd) {
        if (parser::isa_node<Kwsplat>(nd)) {
            return true;
        }

        if (parser::isa_node<ForwardedKwrestArg>(nd)) {
            return true;
        }

        if (auto *pair = parser::cast_node<Pair>(nd)) {
            return parser::isa_node<Symbol>(pair->key.get());
        }

        return false;
    }

    unique_ptr<Node> associate(const token *begin, sorbet::parser::NodeVec pairs, const token *end) {
        ENFORCE((begin == nullptr && end == nullptr) || (begin != nullptr && end != nullptr));
        auto isKwargs = begin == nullptr && end == nullptr &&
                        absl::c_all_of(pairs, [](const auto &nd) { return isKeywordHashElement(nd.get()); });
        return make_unique<Hash>(collectionLoc(begin, pairs, end), isKwargs, std::move(pairs));
    }

    unique_ptr<Node> assoc_error(const token *label, const token *fcall) {
        auto recv = nullptr;
        auto method = gs_.enterNameUTF8(fcall->view());
        auto send = make_unique<Send>(tokLoc(fcall), recv, method, tokLoc(fcall), NodeVec());
        return pair_keyword(label, std::move(send));
    }

    unique_ptr<Node> attrAsgn(unique_ptr<Node> receiver, const token *dot, const token *selector, bool masgn) {
        core::NameRef method = gs_.enterNameUTF8(selector->asString() + "=");
        auto selectorLoc = tokLoc(selector);
        core::LocOffsets loc = receiver->loc.join(selectorLoc);
        if ((dot != nullptr) && dot->view() == "&.") {
            if (masgn) {
                error(ruby_parser::dclass::CSendInLHSOfMAsgn, tokLoc(dot));
            }
            return make_unique<CSend>(loc, std::move(receiver), method, selectorLoc, sorbet::parser::NodeVec());
        }
        return make_unique<Send>(loc, std::move(receiver), method, selectorLoc, sorbet::parser::NodeVec());
    }

    unique_ptr<Node> backRef(const token *tok) {
        return make_unique<Backref>(tokLoc(tok), gs_.enterNameUTF8(tok->view()));
    }

    unique_ptr<Node> begin(const token *begin, unique_ptr<Node> body, const token *end) {
        core::LocOffsets loc;
        if (begin != nullptr) {
            loc = tokLoc(begin).join(tokLoc(end));
        } else {
            loc = body->loc;
        }

        if (body == nullptr) {
            return make_unique<Begin>(loc, sorbet::parser::NodeVec());
        }
        if (parser::isa_node<Begin>(body.get())) {
            if (begin == nullptr && end == nullptr) {
                // Synthesized (begin) from compstmt "a; b" or (mlhs)
                // from multi_lhs "(a, b) = *foo".
                return body;
            }
        }
        if (parser::isa_node<Mlhs>(body.get())) {
            if (begin != nullptr) { // If there's parentheses, include them in the location.
                body->loc = loc;
            }
            return body;
        }

        return make_unique<Begin>(loc, NodeVec1(std::move(body)));
    }

    unique_ptr<Node> beginBody(unique_ptr<Node> body, sorbet::parser::NodeVec rescueBodies, const token *elseTok,
                               unique_ptr<Node> else_, const token *ensure_tok, unique_ptr<Node> ensure) {
        if (!rescueBodies.empty()) {
            if (else_ == nullptr) {
                body = make_unique<Rescue>(maybe_loc(body).join(rescueBodies.back()->loc), std::move(body),
                                           std::move(rescueBodies), nullptr);
            } else {
                body = make_unique<Rescue>(maybe_loc(body).join(else_->loc), std::move(body), std::move(rescueBodies),
                                           std::move(else_));
            }
        } else if (elseTok != nullptr) {
            sorbet::parser::NodeVec stmts;
            if (body != nullptr) {
                if (auto *b = parser::cast_node<Begin>(body.get())) {
                    stmts = std::move(b->stmts);
                } else {
                    stmts.emplace_back(std::move(body));
                }
            }
            auto elseLoc = tokLoc(elseTok).join(maybe_loc(else_));
            stmts.emplace_back(make_unique<Begin>(elseLoc, NodeVec1(std::move(else_))));

            body = make_unique<Begin>(collectionLoc(stmts), std::move(stmts));
        }

        if (ensure_tok != nullptr) {
            core::LocOffsets loc;
            if (body != nullptr) {
                loc = body->loc;
            } else {
                loc = tokLoc(ensure_tok);
            }
            loc = loc.join(maybe_loc(ensure));
            body = make_unique<Ensure>(loc, std::move(body), std::move(ensure));
        }

        return body;
    }

    unique_ptr<Node> beginKeyword(const token *begin, unique_ptr<Node> body, const token *end) {
        core::LocOffsets loc = tokLoc(begin).join(tokLoc(end));
        if (body != nullptr) {
            auto *b = parser::cast_node<Begin>(body.get());
            // Only flatten the `Begin` that `compstmt` synthesizes for `a; b`, which always has
            // several statements. A `Begin` with fewer came from parens, like `begin (a; b) end`,
            // and keeps the parens' loc.
            if (b != nullptr && b->stmts.size() > 1) {
                return make_unique<Kwbegin>(loc, std::move(b->stmts));
            } else {
                return make_unique<Kwbegin>(loc, NodeVec1(std::move(body)));
            }
        }
        return make_unique<Kwbegin>(loc, sorbet::parser::NodeVec());
    }

    unique_ptr<Node> binaryOp(unique_ptr<Node> receiver, const token *oper, unique_ptr<Node> arg) {
        core::LocOffsets loc = receiver->loc.join(arg->loc);

        auto args = NodeVec1(std::move(arg));

        return make_unique<Send>(loc, std::move(receiver), gs_.enterNameUTF8(oper->view()), tokLoc(oper),
                                 std::move(args));
    }

    unique_ptr<Node> block(unique_ptr<Node> methodCall, const token *begin, unique_ptr<Node> args,
                           unique_ptr<Node> body, const token *end) {
        if (auto *y = parser::cast_node<Yield>(methodCall.get())) {
            error_without_recovery(ruby_parser::dclass::BlockGivenToYield, y->loc);
            return make_unique<Yield>(y->loc, sorbet::parser::NodeVec());
        }

        sorbet::parser::NodeVec *callargs = nullptr;
        if (auto *s = parser::cast_node<Send>(methodCall.get())) {
            callargs = &s->args;
        }
        if (auto *s = parser::cast_node<CSend>(methodCall.get())) {
            callargs = &s->args;
        }
        if (auto *s = parser::cast_node<Super>(methodCall.get())) {
            callargs = &s->args;
        }
        if (callargs != nullptr && !callargs->empty()) {
            if (auto *bp = parser::cast_node<BlockPass>(callargs->back().get())) {
                error(ruby_parser::dclass::BlockAndBlockarg, bp->loc);
            } else if (auto *fa = parser::cast_node<ForwardedArgs>(callargs->back().get())) {
                error(ruby_parser::dclass::BlockAndBlockarg, fa->loc);
            }
        }

        auto blockLoc = tokLoc(begin).join(tokLoc(end));

        auto style = BlockStyle::Present;
        ENFORCE(end != nullptr);
        if (end != nullptr) {
            style = end->type() == ruby_parser::token_type::tRCURLY ? BlockStyle::Braces : BlockStyle::DoEnd;
        }

        Node &n = *methodCall;
        const type_info &ty = typeid(n);
        if (ty == typeid(Send) || ty == typeid(CSend) || ty == typeid(Super) || ty == typeid(ZSuper)) {
            auto loc = methodCall->loc.join(blockLoc);
            return make_unique<Block>(loc, blockLoc, std::move(methodCall), std::move(args), std::move(body), style);
        }

        sorbet::parser::NodeVec *exprs;
        typecase(
            methodCall.get(), [&](Break *b) { exprs = &b->exprs; },

            [&](Return *r) { exprs = &r->exprs; },

            [&](Next *n) { exprs = &n->exprs; },

            [&](Node *n) { Exception::raise("Unexpected send node: {}", n->nodeName()); });

        auto &send = exprs->front();
        auto loc = send->loc.join(blockLoc);
        unique_ptr<Node> block =
            make_unique<Block>(loc, blockLoc, std::move(send), std::move(args), std::move(body), style);
        exprs->front().swap(block);
        return methodCall;
    }

    unique_ptr<Node> blockPass(const token *amper, unique_ptr<Node> arg) {
        if (arg == nullptr) {
            return make_unique<BlockPass>(tokLoc(amper), nullptr);
        }

        return make_unique<BlockPass>(tokLoc(amper).join(arg->loc), std::move(arg));
    }

    unique_ptr<Node> blockarg(const token *amper, const token *name) {
        core::LocOffsets loc;
        core::NameRef nm;

        if (name != nullptr) { // A named block parameter, like `def foo(&block)`
            loc = tokLoc(name);
            nm = gs_.enterNameUTF8(name->view());
            checkReservedForNumberedParameters(name->view(), loc);
        } else { // An anonymous block parameter, like `def foo(&)`
            loc = tokLoc(amper);
            nm = core::Names::ampersand();
        }

        return make_unique<BlockParam>(loc, nm);
    }

    unique_ptr<Node> callLambda(const token *lambda) {
        auto loc = tokLoc(lambda);
        auto kernel = make_unique<ResolvedConst>(loc, core::Symbols::Kernel());
        return make_unique<Send>(loc, std::move(kernel), core::Names::lambda(), loc, NodeVec());
    }

    unique_ptr<Node> call_method(unique_ptr<Node> receiver, const token *dot, const token *selector,
                                 const token *lparen, sorbet::parser::NodeVec args, const token *rparen) {
        core::LocOffsets selectorLoc, startLoc;
        if (selector != nullptr) {
            selectorLoc = tokLoc(selector);
        } else {
            selectorLoc = tokLoc(dot);
        }
        if (receiver == nullptr) {
            startLoc = selectorLoc;
        } else {
            startLoc = receiver->loc;
        }

        core::LocOffsets loc;
        if (rparen != nullptr) {
            loc = startLoc.join(tokLoc(rparen));
        } else if (!args.empty()) {
            loc = startLoc.join(args.back()->loc);
        } else {
            loc = startLoc.join(selectorLoc);
        }

        core::NameRef method;
        if (selector == nullptr) {
            // when the selector is missing, this is a use of the `call` method.
            method = core::Names::call();
        } else {
            method = gs_.enterNameUTF8(selector->view());
        }

        if ((dot != nullptr) && dot->view() == "&.") {
            return make_unique<CSend>(loc, std::move(receiver), method, selectorLoc, std::move(args));
        } else {
            return make_unique<Send>(loc, std::move(receiver), method, selectorLoc, std::move(args));
        }
    }

    unique_ptr<Node> call_method_error(unique_ptr<Node> receiver, const token *dot) {
        auto loc = receiver->loc;
        if (dot != nullptr) {
            loc = loc.join(tokLoc(dot));
        }

        auto methodLoc = loc.copyEndWithZeroLength();

        auto method = core::Names::methodNameMissing();
        if ((dot != nullptr) && dot->view() == "&.") {
            return make_unique<CSend>(loc, std::move(receiver), method, methodLoc, sorbet::parser::NodeVec{});
        } else {
            return make_unique<Send>(loc, std::move(receiver), method, methodLoc, sorbet::parser::NodeVec{});
        }
    }

    unique_ptr<Node> case_(const token *case_, unique_ptr<Node> expr, sorbet::parser::NodeVec whenBodies,
                           const token *elseTok, unique_ptr<Node> elseBody, const token *end) {
        if (elseTok != nullptr && elseBody == nullptr) {
            elseBody = empty_else(elseTok);
        }
        return make_unique<Case>(tokLoc(case_).join(tokLoc(end)), std::move(expr), std::move(whenBodies),
                                 std::move(elseBody));
    }

    unique_ptr<Node> case_error(const token *case_, unique_ptr<Node> cond, const token *end) {
        auto loc = tokLoc(case_);
        if (end != nullptr) {
            loc = loc.join(tokLoc(end));
        }
        auto zloc = loc.copyWithZeroLength();
        auto whenPatterns = NodeVec1(error_node(loc.beginPos(), loc.beginPos()));
        auto whens = NodeVec1(make_unique<When>(zloc, std::move(whenPatterns), nullptr));
        return make_unique<Case>(loc, std::move(cond), std::move(whens), nullptr);
    }

    unique_ptr<Node> case_match(const token *case_, unique_ptr<Node> expr, sorbet::parser::NodeVec inBodies,
                                const token *elseTok, unique_ptr<Node> elseBody, const token *end) {
        if (elseTok != nullptr && elseBody == nullptr) {
            elseBody = empty_else(elseTok);
        }
        return make_unique<CaseMatch>(tokLoc(case_).join(tokLoc(end)), std::move(expr), std::move(inBodies),
                                      std::move(elseBody));
    }

    unique_ptr<Node> character(const token *char_) {
        return make_unique<String>(tokLoc(char_), gs_.enterNameUTF8(char_->view()));
    }

    unique_ptr<Node> complex(const token *tok) {
        return make_unique<Complex>(tokLoc(tok), tok->view());
    }

    unique_ptr<Node> compstmt(sorbet::parser::NodeVec nodes) {
        switch (nodes.size()) {
            case 0:
                return nullptr;
            case 1:
                return std::move(nodes.back());
            default:
                return make_unique<Begin>(collectionLoc(nodes), std::move(nodes));
        }
    }

    unique_ptr<Node> condition(const token *cond_tok, unique_ptr<Node> cond, const token *then, unique_ptr<Node> ifTrue,
                               const token *else_, unique_ptr<Node> ifFalse, const token *end) {
        core::LocOffsets loc = tokLoc(cond_tok).join(cond->loc);
        if (then != nullptr) {
            loc = loc.join(tokLoc(then));
        }
        if (ifTrue != nullptr) {
            loc = loc.join(ifTrue->loc);
        }
        if (else_ != nullptr) {
            loc = loc.join(tokLoc(else_));
        }
        if (ifFalse != nullptr) {
            loc = loc.join(ifFalse->loc);
        }
        if (end != nullptr) {
            loc = loc.join(tokLoc(end));
        }

        // Mark an empty body, and an `else` with nothing after it, with an `EmptyElse`, so that a missing
        // branch means that there's no `else` keyword. The `else` of an `if` or `elsif` arrives as
        // `ifFalse`, already marked, and the `else` of an `unless` arrives as `ifTrue`.
        auto isUnless = cond_tok->type() == ruby_parser::token_type::kUNLESS;
        auto &body = isUnless ? ifFalse : ifTrue;
        if (body == nullptr) {
            body = make_unique<EmptyElse>(cond->loc.copyEndWithZeroLength());
        }
        if (isUnless && else_ != nullptr && ifTrue == nullptr) {
            ifTrue = empty_else(else_);
        }

        return make_unique<If>(loc, transformCondition(std::move(cond)), std::move(ifTrue), std::move(ifFalse));
    }

    unique_ptr<Node> conditionMod(unique_ptr<Node> ifTrue, unique_ptr<Node> ifFalse, unique_ptr<Node> cond) {
        core::LocOffsets loc = cond->loc;
        if (ifTrue != nullptr) {
            loc = loc.join(ifTrue->loc);
        } else {
            loc = loc.join(ifFalse->loc);
        }
        return make_unique<If>(loc, transformCondition(std::move(cond)), std::move(ifTrue), std::move(ifFalse));
    }

    unique_ptr<Node> const_(const token *name) {
        return make_unique<Const>(tokLoc(name), nullptr, gs_.enterNameConstant(name->view()));
    }

    unique_ptr<Node> const_pattern(unique_ptr<Node> const_, const token *begin, unique_ptr<Node> pattern,
                                   const token *end) {
        return make_unique<ConstPattern>(const_->loc.join(tokLoc(end)), std::move(const_), std::move(pattern));
    }

    unique_ptr<Node> constFetch(unique_ptr<Node> scope, const token *colon, const token *name) {
        return make_unique<Const>(scope->loc.join(tokLoc(name)), std::move(scope), gs_.enterNameConstant(name->view()));
    }

    unique_ptr<Node> constFetchError(unique_ptr<Node> scope, const token *colon) {
        return make_unique<Const>(scope->loc.join(tokLoc(colon)), std::move(scope),
                                  core::Names::Constants::ConstantNameMissing());
    }

    unique_ptr<Node> constGlobal(const token *colon, const token *name) {
        return make_unique<Const>(tokLoc(colon).join(tokLoc(name)), make_unique<Cbase>(tokLoc(colon)),
                                  gs_.enterNameConstant(name->view()));
    }

    unique_ptr<Node> constOpAssignable(unique_ptr<Node> node) {
        if (auto *c = parser::cast_node<Const>(node.get())) {
            return make_unique<ConstLhs>(c->loc, std::move(c->scope), c->name);
        }

        return node;
    }

    unique_ptr<Node> cvar(const token *tok) {
        auto view = tok->view();
        auto name = view == "@@" ? core::Names::cvarNameMissing() : gs_.enterNameUTF8(view);
        return make_unique<CVar>(tokLoc(tok), name);
    }

    unique_ptr<Node> dedentString(unique_ptr<Node> node, size_t dedentLevel) {
        Dedenter dedenter(dedentLevel);
        auto dedentLiteral = [&](String *s) {
            if (auto text = dedenter.dedent(s->val.shortName(gs_))) {
                s->val = gs_.enterNameUTF8(*text);
            }
        };
        auto dedentParts = [&](NodeVec &parts) {
            for (const auto &part : parts) {
                if (auto *s = parser::cast_node<String>(part.get())) {
                    dedentLiteral(s);
                } else {
                    dedenter.interrupt();
                }
            }

            auto isEmptyString = [](const auto &part) {
                auto *s = parser::cast_node<String>(part.get());
                return s && s->val == core::Names::empty();
            };
            parts.erase(std::remove_if(parts.begin(), parts.end(), isEmptyString), parts.end());
        };

        typecase(
            node.get(), [&](String *s) { dedentLiteral(s); }, [&](DString *d) { dedentParts(d->nodes); },
            [&](XString *x) { dedentParts(x->nodes); },
            [&](Node *n) { Exception::raise("Unexpected dedent node: {}", n->nodeName()); });

        return node;
    }

    unique_ptr<Node> def_class(const token *class_, unique_ptr<Node> name, const token *lt_,
                               unique_ptr<Node> superclass, unique_ptr<Node> body, const token *end_) {
        core::LocOffsets declLoc = tokLoc(class_).join(maybe_loc(name)).join(maybe_loc(superclass));
        core::LocOffsets loc = tokLoc(class_, end_);

        return make_unique<Class>(loc, declLoc, std::move(name), std::move(superclass), std::move(body));
    }

    unique_ptr<Node> defEndlessMethod(unique_ptr<Node> defHead, unique_ptr<Node> args, const token *equal,
                                      unique_ptr<Node> body) {
        auto *head = parser::cast_node<DefnHead>(defHead.get());
        core::LocOffsets declLoc = head->loc.join(maybe_loc(args));
        core::LocOffsets loc = head->loc.join(body->loc);
        std::string name = head->name.toString(gs_);

        checkEndlessSetter(name, declLoc);
        checkReservedForNumberedParameters(name, declLoc);

        return make_unique<DefMethod>(loc, declLoc, gs_.enterNameUTF8(name), std::move(args), std::move(body));
    }

    unique_ptr<Node> defEndlessSingleton(unique_ptr<Node> defHead, unique_ptr<Node> args, const token *equal,
                                         unique_ptr<Node> body) {
        auto *head = parser::cast_node<DefsHead>(defHead.get());
        core::LocOffsets declLoc = head->loc.join(maybe_loc(args));
        core::LocOffsets loc = head->loc.join(body->loc);
        std::string name = head->name.toString(gs_);

        checkEndlessSetter(name, declLoc);
        checkReservedForNumberedParameters(name, declLoc);

        return make_unique<DefS>(loc, declLoc, std::move(head->definee), head->name, std::move(args), std::move(body));
    }

    unique_ptr<Node> defMethod(unique_ptr<Node> defHead, unique_ptr<Node> args, unique_ptr<Node> body,
                               const token *end) {
        auto *head = parser::cast_node<DefnHead>(defHead.get());
        core::LocOffsets declLoc = head->loc.join(maybe_loc(args));
        core::LocOffsets loc = head->loc.join(tokLoc(end));
        std::string name = head->name.toString(gs_);

        checkReservedForNumberedParameters(name, declLoc);

        return make_unique<DefMethod>(loc, declLoc, gs_.enterNameUTF8(name), std::move(args), std::move(body));
    }

    unique_ptr<Node> defModule(const token *module, unique_ptr<Node> name, unique_ptr<Node> body, const token *end_) {
        core::LocOffsets declLoc = tokLoc(module).join(maybe_loc(name));
        core::LocOffsets loc = tokLoc(module, end_);
        return make_unique<Module>(loc, declLoc, std::move(name), std::move(body));
    }

    unique_ptr<Node> defnHead(const token *def, const token *name) {
        core::LocOffsets declLoc = tokLoc(def, name);

        return make_unique<DefnHead>(declLoc, gs_.enterNameUTF8(name->view()));
    }

    unique_ptr<Node> def_sclass(const token *class_, const token *lshft_, unique_ptr<Node> expr, unique_ptr<Node> body,
                                const token *end_) {
        core::LocOffsets declLoc = tokLoc(class_);
        core::LocOffsets loc = tokLoc(class_, end_);
        return make_unique<SClass>(loc, declLoc, std::move(expr), std::move(body));
    }

    unique_ptr<Node> defnHeadError(const token *def) {
        return make_unique<DefnHead>(tokLoc(def), core::Names::methodDefNameMissing());
    }

    unique_ptr<Node> defsHead(const token *def, unique_ptr<Node> definee, const token *dot, const token *name) {
        core::LocOffsets declLoc = tokLoc(def, name);

        return make_unique<DefsHead>(declLoc, std::move(definee), gs_.enterNameUTF8(name->view()));
    }

    unique_ptr<Node> defsHeadError(const token *def, unique_ptr<Node> definee, const token *dot) {
        core::LocOffsets declLoc = tokLoc(def, dot);

        return make_unique<DefsHead>(declLoc, std::move(definee), core::Names::methodDefNameMissing());
    }

    unique_ptr<Node> defSingleton(unique_ptr<Node> defHead, unique_ptr<Node> args, unique_ptr<Node> body,
                                  const token *end) {
        auto *head = parser::cast_node<DefsHead>(defHead.get());
        core::LocOffsets declLoc = head->loc.join(maybe_loc(args));
        core::LocOffsets loc = head->loc.join(tokLoc(end));

        if (isLiteralNode(*(head->definee.get()))) {
            error(ruby_parser::dclass::SingletonLiteral, head->definee->loc);
        }
        checkReservedForNumberedParameters(head->name.toString(gs_), declLoc);

        return make_unique<DefS>(loc, declLoc, std::move(head->definee), head->name, std::move(args), std::move(body));
    }

    unique_ptr<Node> empty_else(const token *tok) {
        return make_unique<EmptyElse>(tokLoc(tok));
    }

    unique_ptr<Node> encodingLiteral(const token *tok) {
        return make_unique<EncodingLiteral>(tokLoc(tok));
    }

    unique_ptr<Node> error_node(size_t begin, size_t end) {
        return make_unique<Const>(locOffset(begin, end), nullptr, core::Names::Constants::ErrorNode());
    }

    unique_ptr<Node> false_(const token *tok) {
        return make_unique<False>(tokLoc(tok));
    }

    unique_ptr<Node> find_pattern(const token *lbrack_t, sorbet::parser::NodeVec elements, const token *rbrack_t) {
        auto loc = collectionLoc(elements);

        if (lbrack_t != nullptr) {
            loc = tokLoc(lbrack_t).join(loc);
        }

        if (rbrack_t != nullptr) {
            loc = loc.join(tokLoc(rbrack_t));
        }

        return make_unique<FindPattern>(loc, std::move(elements));
    }

    unique_ptr<Node> fileLiteral(const token *tok) {
        return make_unique<FileLiteral>(tokLoc(tok));
    }

    unique_ptr<Node> float_(const token *tok) {
        return make_unique<Float>(tokLoc(tok), tok->view());
    }

    unique_ptr<Node> floatComplex(const token *tok) {
        return make_unique<Complex>(tokLoc(tok), tok->view());
    }

    unique_ptr<Node> for_(const token *for_, unique_ptr<Node> iterator, const token *in_, unique_ptr<Node> iteratee,
                          const token *do_, unique_ptr<Node> body, const token *end) {
        return make_unique<For>(tokLoc(for_).join(tokLoc(end)), std::move(iterator), std::move(iteratee),
                                std::move(body));
    }

    unique_ptr<Node> forward_arg(const token *begin, const token *dots, const token *end) {
        return make_unique<ForwardArg>(tokLoc(dots));
    }

    unique_ptr<Node> forwarded_args(const token *dots) {
        if (!driver_->lex.is_declared_forward_args()) {
            error_without_recovery(ruby_parser::dclass::UnexpectedToken, tokLoc(dots), "\"...\"");
        }
        return make_unique<ForwardedArgs>(tokLoc(dots));
    }

    unique_ptr<Node> forwarded_restarg(const token *star) {
        return make_unique<ForwardedRestArg>(tokLoc(star));
    }

    unique_ptr<Node> forwarded_kwrestarg(const token *dstar) {
        return make_unique<ForwardedKwrestArg>(tokLoc(dstar));
    }

    unique_ptr<Node> gvar(const token *tok) {
        return make_unique<GVar>(tokLoc(tok), gs_.enterNameUTF8(tok->view()));
    }

    unique_ptr<Node> hash_pattern(const token *begin, sorbet::parser::NodeVec kwargs, const token *end) {
        UnorderedMap<core::NameRef, core::LocOffsets> map;
        checkDuplicateParams(kwargs, map);
        auto loc = collectionLoc(kwargs);
        if (begin != nullptr) {
            loc = tokLoc(begin).join(loc);
        }
        if (end != nullptr) {
            loc = loc.join(tokLoc(end));
        }
        return make_unique<HashPattern>(loc, std::move(kwargs));
    }

    unique_ptr<Node> ident(const token *tok) {
        return make_unique<Ident>(tokLoc(tok), gs_.enterNameUTF8(tok->view()));
    }

    unique_ptr<Node> if_guard(const token *tok, unique_ptr<Node> if_body) {
        return make_unique<IfGuard>(tokLoc(tok).join(if_body->loc), std::move(if_body));
    }

    unique_ptr<Node> in_pattern(const token *inTok, unique_ptr<Node> pattern, unique_ptr<Node> guard,
                                const token *thenTok, unique_ptr<Node> body) {
        return make_unique<InPattern>(tokLoc(inTok).join(maybe_loc(body)), std::move(pattern), std::move(guard),
                                      std::move(body));
    }

    unique_ptr<Node> index(unique_ptr<Node> receiver, const token *lbrack, sorbet::parser::NodeVec indexes,
                           const token *rbrack) {
        // Empty funLoc implies that errors should use the callLoc
        return make_unique<Send>(receiver->loc.join(tokLoc(rbrack)), std::move(receiver), core::Names::squareBrackets(),
                                 tokLoc(lbrack).copyWithZeroLength(), std::move(indexes));
    }

    unique_ptr<Node> indexAsgn(unique_ptr<Node> receiver, const token *lbrack, sorbet::parser::NodeVec indexes,
                               const token *rbrack) {
        return make_unique<Send>(receiver->loc.join(tokLoc(rbrack)), std::move(receiver),
                                 core::Names::squareBracketsEq(), tokLoc(lbrack).copyWithZeroLength(),
                                 std::move(indexes));
    }

    unique_ptr<Node> integer(const token *tok) {
        return make_unique<Integer>(tokLoc(tok), tok->view());
    }

    unique_ptr<Node> itparams(const token *tok, sorbet::parser::NodeVec declaringNodes) {
        ENFORCE(!declaringNodes.empty(), "ItParam node created without declaring node.");
        // The 'it' parameter is a single implicit parameter for blocks.
        // In error cases (mixing 'it' with numbered params), there may be multiple nodes,
        // but we only use the first one (which should be the 'it' LVar).

        auto loc = tokLoc(tok).copyEndWithZeroLength();

        return make_unique<ItParam>(loc, std::move(declaringNodes[0]));
    }

    unique_ptr<Node> ivar(const token *tok) {
        auto view = tok->view();
        auto name = view == "@" ? core::Names::ivarNameMissing() : gs_.enterNameUTF8(view);
        return make_unique<IVar>(tokLoc(tok), name);
    }

    unique_ptr<Node> keywordBreak(const token *keyword, const token *lparen, sorbet::parser::NodeVec args,
                                  const token *rparen) {
        core::LocOffsets loc = tokLoc(keyword).join(collectionLoc(lparen, args, rparen));
        return make_unique<Break>(loc, std::move(args));
    }

    unique_ptr<Node> keywordDefined(const token *keyword, const token *lparen, unique_ptr<Node> arg,
                                    const token *rparen) {
        auto loc = tokLoc(keyword);
        if (rparen != nullptr) {
            loc = loc.join(tokLoc(rparen));
        } else {
            loc = loc.join(arg->loc);
        }
        return make_unique<Defined>(loc, std::move(arg));
    }

    unique_ptr<Node> keywordNext(const token *keyword, const token *lparen, sorbet::parser::NodeVec args,
                                 const token *rparen) {
        return make_unique<Next>(tokLoc(keyword).join(collectionLoc(lparen, args, rparen)), std::move(args));
    }

    unique_ptr<Node> keywordRedo(const token *keyword) {
        return make_unique<Redo>(tokLoc(keyword));
    }

    unique_ptr<Node> keywordRetry(const token *keyword) {
        return make_unique<Retry>(tokLoc(keyword));
    }

    unique_ptr<Node> keywordReturn(const token *keyword, const token *lparen, sorbet::parser::NodeVec args,
                                   const token *rparen) {
        core::LocOffsets loc = tokLoc(keyword).join(collectionLoc(lparen, args, rparen));
        return make_unique<Return>(loc, std::move(args));
    }

    unique_ptr<Node> keywordSuper(const token *keyword, const token *lparen, sorbet::parser::NodeVec args,
                                  const token *rparen) {
        core::LocOffsets loc = tokLoc(keyword);
        core::LocOffsets argloc = collectionLoc(lparen, args, rparen);
        if (argloc.exists()) {
            loc = loc.join(argloc);
        }
        return make_unique<Super>(loc, std::move(args));
    }

    unique_ptr<Node> keywordYield(const token *keyword, const token *lparen, sorbet::parser::NodeVec args,
                                  const token *rparen) {
        core::LocOffsets loc = tokLoc(keyword).join(collectionLoc(lparen, args, rparen));
        if (!args.empty() && parser::isa_node<BlockPass>(args.back().get())) {
            error_without_recovery(ruby_parser::dclass::BlockGivenToYield, loc);
        }
        return make_unique<Yield>(loc, std::move(args));
    }

    unique_ptr<Node> keywordZsuper(const token *keyword) {
        return make_unique<ZSuper>(tokLoc(keyword));
    }

    unique_ptr<Node> kwarg(const token *name) {
        core::LocOffsets loc = tokLoc(name);
        checkReservedForNumberedParameters(name->view(), loc);

        return make_unique<Kwarg>(loc, gs_.enterNameUTF8(name->view()));
    }

    unique_ptr<Node> kwoptarg(const token *name, unique_ptr<Node> value) {
        core::LocOffsets loc = tokLoc(name);
        checkReservedForNumberedParameters(name->view(), loc);

        return make_unique<Kwoptarg>(loc.join(value->loc), gs_.enterNameUTF8(name->view()), tokLoc(name),
                                     std::move(value));
    }

    unique_ptr<Node> kwnilarg(unique_ptr<Node> node) {
        return make_unique<Kwnilarg>(node->loc);
    }

    unique_ptr<Node> kwrestarg(const token *dstar, const token *name) {
        core::LocOffsets loc;
        core::NameRef nm;

        if (name != nullptr) { // A named keyword rest parameter, like `def foo(**kwargs)`
            loc = tokLoc(name);
            nm = gs_.enterNameUTF8(name->view());
            checkReservedForNumberedParameters(name->view(), loc);
        } else { // An anonymous keyword rest parameter, like `def foo(**)`
            loc = tokLoc(dstar);
            nm = core::Names::starStar();
        }

        return make_unique<Kwrestarg>(loc, nm);
    }

    unique_ptr<Node> kwsplat(const token *dstar, unique_ptr<Node> arg) {
        return make_unique<Kwsplat>(tokLoc(dstar).join(arg->loc), std::move(arg));
    }

    unique_ptr<Node> line_literal(const token *tok) {
        return make_unique<LineLiteral>(tokLoc(tok));
    }

    unique_ptr<Node> logicalAnd(unique_ptr<Node> lhs, const token *op, unique_ptr<Node> rhs) {
        return make_unique<And>(lhs->loc.join(rhs->loc), std::move(lhs), std::move(rhs));
    }

    unique_ptr<Node> logicalOr(unique_ptr<Node> lhs, const token *op, unique_ptr<Node> rhs) {
        return make_unique<Or>(lhs->loc.join(rhs->loc), std::move(lhs), std::move(rhs));
    }

    unique_ptr<Node> loopUntil(const token *keyword, unique_ptr<Node> cond, const token *do_, unique_ptr<Node> body,
                               const token *end) {
        return make_unique<Until>(tokLoc(keyword).join(tokLoc(end)), std::move(cond), std::move(body));
    }

    unique_ptr<Node> loopUntil_mod(unique_ptr<Node> body, unique_ptr<Node> cond) {
        if (parser::isa_node<Kwbegin>(body.get())) {
            return make_unique<UntilPost>(body->loc.join(cond->loc), std::move(cond), std::move(body));
        }

        return make_unique<Until>(body->loc.join(cond->loc), std::move(cond), std::move(body));
    }

    unique_ptr<Node> loop_while(const token *keyword, unique_ptr<Node> cond, const token *do_, unique_ptr<Node> body,
                                const token *end) {
        return make_unique<While>(tokLoc(keyword).join(tokLoc(end)), std::move(cond), std::move(body));
    }

    unique_ptr<Node> loop_while_mod(unique_ptr<Node> body, unique_ptr<Node> cond) {
        if (parser::isa_node<Kwbegin>(body.get())) {
            return make_unique<WhilePost>(body->loc.join(cond->loc), std::move(cond), std::move(body));
        }

        return make_unique<While>(body->loc.join(cond->loc), std::move(cond), std::move(body));
    }

    unique_ptr<Node> match_alt(unique_ptr<Node> left, const token *pipe, unique_ptr<Node> right) {
        return make_unique<MatchAlt>(left->loc.join(right->loc), std::move(left), std::move(right));
    }

    unique_ptr<Node> match_as(unique_ptr<Node> value, const token *assoc, unique_ptr<Node> as) {
        return make_unique<MatchAs>(value->loc.join(as->loc), std::move(value), std::move(as));
    }

    unique_ptr<Node> match_label(unique_ptr<Node> label) {
        if (auto *pair = parser::cast_node<Pair>(label.get())) {
            if (auto *key = parser::cast_node<Symbol>(pair->key.get())) {
                // Label key is a symbol `sym: val`
                return match_var_hash(label->loc, key->val.show(gs_));
            } else if (auto *key = parser::cast_node<DSymbol>(pair->key.get())) {
                if (key->nodes.empty()) {
                    error_without_recovery(ruby_parser::dclass::InvalidKey, key->loc);
                    return error_node(key->loc.beginPos(), key->loc.endPos());
                }
                // Label key is a quoted string `"sym": val`
                return match_var_hash_from_str(std::move(key->nodes));
            }
            ENFORCE(false, "MatchLabel label key is not a Symbol nor a quoted one");
        }
        ENFORCE(false, "MatchLabel label is not a Pair node");
        return nullptr;
    }

    unique_ptr<Node> match_op(unique_ptr<Node> receiver, const token *oper, unique_ptr<Node> arg) {
        // TODO(nelhage): If the LHS here is a regex literal with (?<...>..)
        // groups, Ruby will autovivify the match groups as locals. If we were
        // to support that, we'd need to analyze that here and call
        // `driver_->lex.declare`.
        core::LocOffsets loc = receiver->loc.join(arg->loc);

        auto args = NodeVec1(std::move(arg));

        return make_unique<Send>(loc, std::move(receiver), gs_.enterNameUTF8(oper->view()), tokLoc(oper),
                                 std::move(args));
    }

    unique_ptr<Node> match_pattern(unique_ptr<Node> lhs, const token *tok, unique_ptr<Node> rhs) {
        return make_unique<MatchPattern>(lhs->loc.join(rhs->loc), std::move(lhs), std::move(rhs));
    }

    unique_ptr<Node> match_pattern_p(unique_ptr<Node> lhs, const token *tok, unique_ptr<Node> rhs) {
        return make_unique<MatchPatternP>(lhs->loc.join(rhs->loc), std::move(lhs), std::move(rhs));
    }

    unique_ptr<Node> match_nil_pattern(const token *dstar, const token *nil) {
        return make_unique<MatchNilPattern>(tokLoc(dstar).join(tokLoc(nil)));
    }

    unique_ptr<Node> match_pair(unique_ptr<Node> label, unique_ptr<Node> value) {
        if (auto *pair = parser::cast_node<Pair>(label.get())) {
            pair->loc = pair->loc.join(value->loc);
            pair->value = std::move(value);

            if (auto *key = parser::cast_node<Symbol>(pair->key.get())) {
                checkDuplicatePatternKey(key->val.show(gs_), label->loc);
                return label;
            } else if (auto *key = parser::cast_node<DSymbol>(pair->key.get())) {
                auto name_str = collapseSymbolStrings(&key->nodes, collectionLoc(key->nodes));
                checkDuplicatePatternKey(name_str, collectionLoc(key->nodes));
                return label;
            }
            ENFORCE(false, "MatchPair label key is not a Symbol nor a quoted one");
        }
        ENFORCE(false, "MatchPair label is not a Pair node");
        return nullptr;
    }

    unique_ptr<Node> match_rest(const token *star, const token *name) {
        if (name != nullptr) {
            return make_unique<MatchRest>(tokLoc(star).join(tokLoc(name)), match_var(name));
        } else {
            return make_unique<MatchRest>(tokLoc(star), nullptr);
        }
    }

    unique_ptr<Node> match_var(const token *name) {
        return match_var_hash(tokLoc(name), name->asString());
    }

    unique_ptr<Node> match_var_hash(core::LocOffsets loc, const std::string name_str) {
        checkLVarName(name_str, loc);
        checkDuplicatePatternVariable(name_str, loc);
        driver_->lex.declare(name_str);
        return make_unique<MatchVar>(loc, gs_.enterNameUTF8(name_str));
    }

    unique_ptr<Node> match_var_hash_from_str(sorbet::parser::NodeVec strings) {
        ENFORCE(!strings.empty());

        auto loc = collectionLoc(strings);
        if (strings.size() > 1) {
            error_without_recovery(ruby_parser::dclass::PatternInterpInVarName, loc);
        }
        auto &node = strings.at(0);
        if (auto *str = parser::cast_node<String>(node.get())) {
            auto name_str = str->val.show(gs_);
            checkLVarName(name_str, loc);
            checkDuplicatePatternVariable(name_str, loc);
            driver_->lex.declare(name_str);
            return make_unique<MatchVar>(loc, gs_.enterNameUTF8(name_str));
        }
        // If we get here, the string contains an interpolation
        // collapseSymbolStrings will emit an error
        auto name_str = collapseSymbolStrings(&strings, loc);
        return make_unique<MatchVar>(loc, gs_.enterNameUTF8(name_str));
    }

    unique_ptr<Node> match_with_trailing_comma(unique_ptr<Node> match) {
        return make_unique<MatchWithTrailingComma>(match->loc, std::move(match));
    }

    unique_ptr<Node> multi_assign(unique_ptr<Node> mlhs, unique_ptr<Node> rhs) {
        return make_unique<Masgn>(mlhs->loc.join(rhs->loc), std::move(mlhs), std::move(rhs));
    }

    unique_ptr<Node> multi_lhs(const token *begin, sorbet::parser::NodeVec items, const token *end) {
        return make_unique<Mlhs>(collectionLoc(begin, items, end), std::move(items));
    }

    unique_ptr<Node> multi_lhs1(const token *begin, unique_ptr<Node> item, const token *end) {
        if (parser::isa_node<Mlhs>(item.get())) {
            if (begin != nullptr) { // If there's parentheses, include them in the location.
                ENFORCE(end != nullptr, "If there's an open parenthesis, there should otherwise be a closing "
                                        "parenthesis (otherwise the parser wouldn't end up here)");
                item->loc = tokLoc(begin, end);
            }
            return item;
        }

        auto args = NodeVec1(std::move(item));
        return make_unique<Mlhs>(collectionLoc(begin, args, end), std::move(args));
    }

    unique_ptr<Node> nil(const token *tok) {
        return make_unique<Nil>(tokLoc(tok));
    }

    unique_ptr<Node> not_op(const token *not_, const token *begin, unique_ptr<Node> receiver, const token *end) {
        auto notLoc = tokLoc(not_);
        if (receiver != nullptr) {
            core::LocOffsets loc;
            if (end != nullptr) {
                loc = notLoc.join(tokLoc(end));
            } else {
                loc = notLoc.join(receiver->loc);
            }
            return make_unique<Send>(loc, transformCondition(std::move(receiver)), core::Names::bang(), notLoc,
                                     sorbet::parser::NodeVec());
        }

        ENFORCE(begin != nullptr && end != nullptr);
        auto body = make_unique<Begin>(tokLoc(begin).join(tokLoc(end)), sorbet::parser::NodeVec());
        return make_unique<Send>(notLoc.join(body->loc), std::move(body), core::Names::bang(),
                                 notLoc.copyWithZeroLength(), sorbet::parser::NodeVec());
    }

    unique_ptr<Node> nth_ref(const token *tok) {
        return make_unique<NthRef>(tokLoc(tok), atoi(tok->asString().c_str()));
    }

    // `tok` is the opening token:
    //     - for blocks, it's opening `do` or `{`
    //     - for lambdas, it's the `->`
    // We use it to set the location of the numparams to a zero-length loc just after, as if you had written:
    //     - `do|_1, _2| ... end`
    //     - `{|_1, _2| ... }`
    //     - `->(_1, _2) { ... }`
    unique_ptr<Node> numparams(const token *tok, sorbet::parser::NodeVec declaringNodes) {
        ENFORCE(!declaringNodes.empty(), "NumParams node created without declaring node.");
        // During desugar we will create implicit arguments for the block based on on the highest
        // numparam used in it's body.

        auto loc = tokLoc(tok).copyEndWithZeroLength();

        return make_unique<NumParams>(loc, std::move(declaringNodes));
    }

    unique_ptr<Node> op_assign(unique_ptr<Node> lhs, const token *op, unique_ptr<Node> rhs) {
        if (parser::isa_node<Backref>(lhs.get()) || parser::isa_node<NthRef>(lhs.get())) {
            error_without_recovery(ruby_parser::dclass::BackrefAssignment, lhs->loc);
        }

        if (op->view() == "&&") {
            return make_unique<AndAsgn>(lhs->loc.join(rhs->loc), std::move(lhs), std::move(rhs));
        }
        if (op->view() == "||") {
            return make_unique<OrAsgn>(lhs->loc.join(rhs->loc), std::move(lhs), std::move(rhs));
        }
        return make_unique<OpAsgn>(lhs->loc.join(rhs->loc), std::move(lhs), gs_.enterNameUTF8(op->view()), tokLoc(op),
                                   std::move(rhs));
    }

    unique_ptr<Node> optarg_(const token *name, const token *eql, unique_ptr<Node> value) {
        core::LocOffsets loc = tokLoc(name);
        checkReservedForNumberedParameters(name->view(), loc);

        return make_unique<OptParam>(loc.join(value->loc), gs_.enterNameUTF8(name->view()), tokLoc(name),
                                     std::move(value));
    }

    unique_ptr<Node> p_ident(const token *tok) {
        auto name_str = tok->asString();
        if (!driver_->lex.is_declared(name_str)) {
            error_without_recovery(ruby_parser::dclass::PatternLVarUndefined, tokLoc(tok), name_str);
        }
        return ident(tok);
    }

    unique_ptr<Node> pair(unique_ptr<Node> key, const token *assoc, unique_ptr<Node> value) {
        return make_unique<Pair>(key->loc.join(value->loc), std::move(key), std::move(value));
    }

    unique_ptr<Node> pair_keyword(const token *key, unique_ptr<Node> value) {
        auto start = clamp((uint32_t)key->start());
        auto end = clamp((uint32_t)key->end());
        if (key->type() == ruby_parser::token_type::tLABEL) {
            // drop the trailing :
            end = clamp(end - 1);
        } else {
            ENFORCE(key->type() == ruby_parser::token_type::tIDENTIFIER);
        }
        auto keyLoc = core::LocOffsets{start, end};

        return make_unique<Pair>(tokLoc(key).join(maybe_loc(value)),
                                 make_unique<Symbol>(keyLoc, gs_.enterNameUTF8(key->view())), std::move(value));
    }

    unique_ptr<Node> pair_label(const token *key) {
        unique_ptr<Node> value;
        if (isupper(key->view().at(0))) {
            value = const_(key);
        } else {
            value = ident(key);
        }

        auto keyLoc = tokLoc(key);
        auto accessible_value = accessible(move(value));
        return make_unique<Pair>(keyLoc, make_unique<Symbol>(keyLoc, gs_.enterNameUTF8(key->view())),
                                 move(accessible_value));
    }

    unique_ptr<Node> pair_quoted(const token *begin, sorbet::parser::NodeVec parts, const token *end,
                                 unique_ptr<Node> value) {
        auto key = symbol_compose(begin, std::move(parts), end);
        return make_unique<Pair>(tokLoc(begin).join(tokLoc(end)).join(maybe_loc(value)), std::move(key),
                                 std::move(value));
    }

    unique_ptr<Node> pin(const token *tok, unique_ptr<Node> var) {
        return make_unique<Pin>(tokLoc(tok).join(var->loc), std::move(var));
    }

    unique_ptr<Node> postexe(const token *begin, unique_ptr<Node> node, const token *rbrace) {
        return make_unique<Postexe>(tokLoc(begin).join(tokLoc(rbrace)), std::move(node));
    }

    unique_ptr<Node> preexe(const token *begin, unique_ptr<Node> node, const token *rbrace) {
        return make_unique<Preexe>(tokLoc(begin).join(tokLoc(rbrace)), std::move(node));
    }

    unique_ptr<Node> procarg0(unique_ptr<Node> arg) {
        return arg;
    }

    unique_ptr<Node> range_exclusive(unique_ptr<Node> lhs, const token *oper, unique_ptr<Node> rhs) {
        core::LocOffsets loc = maybe_loc(lhs).join(tokLoc(oper)).join(maybe_loc(rhs));
        return make_unique<ERange>(loc, std::move(lhs), std::move(rhs));
    }

    unique_ptr<Node> range_inclusive(unique_ptr<Node> lhs, const token *oper, unique_ptr<Node> rhs) {
        core::LocOffsets loc = maybe_loc(lhs).join(tokLoc(oper)).join(maybe_loc(rhs));
        return make_unique<IRange>(loc, std::move(lhs), std::move(rhs));
    }

    unique_ptr<Node> rational(const token *tok) {
        return make_unique<Rational>(tokLoc(tok), tok->view());
    }

    unique_ptr<Node> regexp_compose(const token *begin, sorbet::parser::NodeVec parts, const token *end,
                                    unique_ptr<Node> options) {
        core::LocOffsets loc = tokLoc(begin).join(tokLoc(end)).join(maybe_loc(options));
        return make_unique<Regexp>(loc, std::move(parts), std::move(options));
    }

    unique_ptr<Node> regexp_options(const token *regopt) {
        return make_unique<Regopt>(tokLoc(regopt), regopt->view());
    }

    unique_ptr<Node> rescue_body(const token *rescue, unique_ptr<Node> excList, const token *assoc,
                                 unique_ptr<Node> excVar, const token *then, unique_ptr<Node> body) {
        core::LocOffsets loc = tokLoc(rescue);
        if (excList != nullptr) {
            loc = loc.join(excList->loc);
        }
        if (excVar != nullptr) {
            loc = loc.join(excVar->loc);
        }
        if (body != nullptr) {
            loc = loc.join(body->loc);
        }
        return make_unique<Resbody>(loc, std::move(excList), std::move(excVar), std::move(body));
    }

    unique_ptr<Node> restarg(const token *star, const token *name) {
        core::LocOffsets loc = tokLoc(star);
        core::NameRef nm;
        core::LocOffsets nameLoc = loc;

        if (name != nullptr) { // A named rest parameter, like `def m(*rest)`
            nameLoc = tokLoc(name);
            loc = loc.join(nameLoc);
            nm = gs_.enterNameUTF8(name->view());
            checkReservedForNumberedParameters(name->view(), nameLoc);
        } else { // Anonymous rest parameter, like `def m(*)`
            nm = core::Names::star();
        }

        return make_unique<RestParam>(loc, nm, nameLoc);
    }

    unique_ptr<Node> implicit_restarg(const token *trailingComma) {
        auto loc = tokLoc(trailingComma).copyEndWithZeroLength();
        auto name = core::Names::restargs();
        return make_unique<RestParam>(loc, name, loc);
    }

    unique_ptr<Node> self_(const token *tok) {
        return make_unique<Self>(tokLoc(tok));
    }

    unique_ptr<Node> shadowarg(const token *name) {
        core::LocOffsets loc = tokLoc(name);
        checkReservedForNumberedParameters(name->view(), loc);

        return make_unique<Shadowarg>(loc, gs_.enterNameUTF8(name->view()));
    }

    unique_ptr<Node> splat(const token *star, unique_ptr<Node> arg) {
        return make_unique<Splat>(tokLoc(star).join(arg->loc), std::move(arg));
    }

    unique_ptr<Node> splat_mlhs(const token *star, unique_ptr<Node> arg) {
        core::LocOffsets loc = tokLoc(star).join(maybe_loc(arg));
        return make_unique<SplatLhs>(loc, std::move(arg));
    }

    unique_ptr<Node> string(const token *string_) {
        return make_unique<String>(tokLoc(string_), gs_.enterNameUTF8(string_->view()));
    }

    unique_ptr<Node> string_compose(const token *begin, sorbet::parser::NodeVec parts, const token *end) {
        if (collapseStringParts(parts)) {
            // only 1 child, either String or DString
            auto firstPart = parts.front().get();

            if (begin == nullptr || end == nullptr) {
                if (auto *s = parser::cast_node<String>(firstPart)) {
                    return make_unique<String>(s->loc, s->val);
                } else if (auto *d = parser::cast_node<DString>(firstPart)) {
                    return make_unique<DString>(d->loc, std::move(d->nodes));
                } else {
                    return nullptr;
                }
            } else {
                auto *s = parser::cast_node<String>(firstPart);
                auto loc = tokLoc(begin).join(tokLoc(end));
                return make_unique<String>(loc, s->val);
            }
        } else {
            core::LocOffsets loc = collectionLoc(begin, parts, end);
            return make_unique<DString>(loc, std::move(parts));
        }
    }

    unique_ptr<Node> string_internal(const token *string_) {
        return make_unique<String>(tokLoc(string_), gs_.enterNameUTF8(string_->view()));
    }

    unique_ptr<Node> symbol(const token *symbol) {
        return make_unique<Symbol>(tokLoc(symbol), gs_.enterNameUTF8(symbol->view()));
    }

    unique_ptr<Node> symbol_compose(const token *begin, sorbet::parser::NodeVec parts, const token *end) {
        if (collapseStringParts(parts)) {
            // only 1 child: String
            auto firstPart = parts.front().get();
            if (auto *s = parser::cast_node<String>(firstPart)) {
                return make_unique<Symbol>(tokLoc(begin, end), s->val);
            } else {
                return nullptr;
            }
        } else {
            return make_unique<DSymbol>(collectionLoc(begin, parts, end), std::move(parts));
        }
    }

    unique_ptr<Node> symbol_internal(const token *symbol) {
        return make_unique<Symbol>(tokLoc(symbol), gs_.enterNameUTF8(symbol->view()));
    }

    unique_ptr<Node> symbols_compose(const token *begin, sorbet::parser::NodeVec parts, const token *end) {
        core::LocOffsets loc = collectionLoc(begin, parts, end);
        sorbet::parser::NodeVec outParts;
        outParts.reserve(parts.size());
        for (auto &p : parts) {
            if (auto *s = parser::cast_node<String>(p.get())) {
                outParts.emplace_back(make_unique<Symbol>(s->loc, s->val));
            } else if (auto *d = parser::cast_node<DString>(p.get())) {
                outParts.emplace_back(make_unique<DSymbol>(d->loc, std::move(d->nodes)));
            } else {
                outParts.emplace_back(std::move(p));
            }
        }
        return make_unique<Array>(loc, std::move(outParts));
    }

    unique_ptr<Node> ternary(unique_ptr<Node> cond, const token *question, unique_ptr<Node> ifTrue, const token *colon,
                             unique_ptr<Node> ifFalse) {
        core::LocOffsets loc = cond->loc.join(ifFalse->loc);
        return make_unique<If>(loc, transformCondition(std::move(cond)), std::move(ifTrue), std::move(ifFalse));
    }

    unique_ptr<Node> true_(const token *tok) {
        return make_unique<True>(tokLoc(tok));
    }

    // A helper for use with indentation-aware error recovery. Mutates `body` by dropping all
    // expressions from it that begin after the end of `truncateToken`.
    unique_ptr<Node> truncateBodyStmt(unique_ptr<Node> body, const token *truncateToken) {
        auto begin = parser::cast_node<Begin>(body.get());
        if (begin == nullptr) {
            // There can also be rescue/else nodes in a bodystmt, but we don't attempt to handle
            // those right now.
            return nullptr;
        }

        auto firstToTruncate = absl::c_find_if(
            begin->stmts, [&](const auto &stmt) { return stmt->loc.beginPos() >= truncateToken->end(); });
        begin->stmts.erase(firstToTruncate, begin->stmts.end());

        return body;
    }

    unique_ptr<Node> unary_op(const token *oper, unique_ptr<Node> receiver) {
        core::LocOffsets loc = tokLoc(oper).join(receiver->loc);

        if (auto *num = parser::cast_node<Integer>(receiver.get())) {
            return make_unique<Integer>(loc, oper->asString() + num->val);
        }

        if (oper->type() != ruby_parser::token_type::tTILDE) {
            if (auto *num = parser::cast_node<Float>(receiver.get())) {
                return make_unique<Float>(loc, oper->asString() + num->val);
            }
            if (auto *num = parser::cast_node<Rational>(receiver.get())) {
                return make_unique<Rational>(loc, oper->asString() + num->val);
            }
        }

        core::NameRef op;
        if (oper->view() == "+") {
            op = core::Names::unaryPlus();
        } else if (oper->view() == "-") {
            op = core::Names::unaryMinus();
        } else {
            op = gs_.enterNameUTF8(oper->view());
        }

        return make_unique<Send>(loc, std::move(receiver), op, tokLoc(oper), sorbet::parser::NodeVec());
    }

    unique_ptr<Node> undefMethod(const token *undef, sorbet::parser::NodeVec name_list) {
        core::LocOffsets loc = tokLoc(undef);
        if (!name_list.empty()) {
            loc = loc.join(name_list.back()->loc);
        }
        return make_unique<Undef>(loc, std::move(name_list));
    }

    unique_ptr<Node> unless_guard(const token *tok, unique_ptr<Node> unless_body) {
        return make_unique<UnlessGuard>(tokLoc(tok).join(unless_body->loc), std::move(unless_body));
    }

    unique_ptr<Node> when(const token *when, sorbet::parser::NodeVec patterns, const token *then,
                          unique_ptr<Node> body) {
        core::LocOffsets loc = tokLoc(when);
        if (body != nullptr) {
            loc = loc.join(body->loc);
        } else if (then != nullptr) {
            loc = loc.join(tokLoc(then));
        } else {
            loc = loc.join(patterns.back()->loc);
        }
        return make_unique<When>(loc, std::move(patterns), std::move(body));
    }

    unique_ptr<Node> word(sorbet::parser::NodeVec parts) {
        core::LocOffsets loc = collectionLoc(parts);
        if (collapseStringParts(parts)) {
            // a single String child
            auto firstPart = parts.front().get();

            if (auto *s = parser::cast_node<String>(firstPart)) {
                return make_unique<String>(s->loc, s->val);
            } else {
                return nullptr;
            }
        } else {
            return make_unique<DString>(loc, std::move(parts));
        }
    }

    unique_ptr<Node> words_compose(const token *begin, sorbet::parser::NodeVec parts, const token *end) {
        return make_unique<Array>(collectionLoc(begin, parts, end), std::move(parts));
    }

    unique_ptr<Node> xstring_compose(const token *begin, sorbet::parser::NodeVec parts, const token *end) {
        return make_unique<XString>(collectionLoc(begin, parts, end), std::move(parts));
    }

    /* End callback methods */

    sorbet::parser::NodeVec convertNodeList(node_list *cargs) {
        sorbet::parser::NodeVec out;
        if (cargs == nullptr) {
            return out;
        }

        auto nodes = cargs->nodes();
        out.reserve(nodes.size());
        for (auto &node : nodes) {
            out.emplace_back(takeNode(std::move(node)));
        }
        return out;
    }

    bool collapseStringParts(sorbet::parser::NodeVec &parts) {
        if (parts.size() != 1) {
            return false;
        }

        auto firstPart = parts.front().get();

        return parser::isa_node<String>(firstPart) || parser::isa_node<DString>(firstPart);
    }

    bool hasCircularArgumentReferences(const Node *node, std::string_view name) {
        if (name == driver_->current_arg_stack.top()) {
            error(ruby_parser::dclass::CircularArgumentReference, node->loc, std::string(name));
            return true;
        }
        return false;
    }

    // TODO
    void checkDuplicateParams(sorbet::parser::NodeVec &params, UnorderedMap<core::NameRef, core::LocOffsets> &map) {
        int pos = -1;
        for (auto &thisParam : params) {
            ++pos;

            if (auto *requiredParam = parser::cast_node<Param>(thisParam.get())) {
                hasDuplicateParam(requiredParam->name, requiredParam->loc, map);
            } else if (auto *optParam = parser::cast_node<OptParam>(thisParam.get())) {
                hasDuplicateParam(optParam->name, optParam->loc, map);
            } else if (auto *restParam = parser::cast_node<RestParam>(thisParam.get())) {
                hasDuplicateParam(restParam->name, restParam->loc, map);
            } else if (auto *blockarg = parser::cast_node<BlockParam>(thisParam.get())) {
                hasDuplicateParam(blockarg->name, blockarg->loc, map);
            } else if (auto *kwarg = parser::cast_node<Kwarg>(thisParam.get())) {
                if (hasDuplicateParam(kwarg->name, kwarg->loc, map)) {
                    kwarg->name = gs_.freshNameUnique(core::UniqueNameKind::MangledKeywordArg, kwarg->name, pos);
                }
            } else if (auto *kwoptarg = parser::cast_node<Kwoptarg>(thisParam.get())) {
                if (hasDuplicateParam(kwoptarg->name, kwoptarg->loc, map)) {
                    kwoptarg->name = gs_.freshNameUnique(core::UniqueNameKind::MangledKeywordArg, kwoptarg->name, pos);
                }
            } else if (auto *kwrestarg = parser::cast_node<Kwrestarg>(thisParam.get())) {
                hasDuplicateParam(kwrestarg->name, kwrestarg->loc, map);
            } else if (auto *shadowarg = parser::cast_node<Shadowarg>(thisParam.get())) {
                hasDuplicateParam(shadowarg->name, shadowarg->loc, map);
            } else if (auto *mlhs = parser::cast_node<Mlhs>(thisParam.get())) {
                checkDuplicateParams(mlhs->exprs, map);
            }
        }
    }

    bool hasDuplicateParam(core::NameRef this_name, core::LocOffsets this_loc,
                           UnorderedMap<core::NameRef, core::LocOffsets> &map) {
        auto that_arg_loc_it = map.find(this_name);

        if (that_arg_loc_it == map.end()) {
            map[this_name] = this_loc;
            return false;
        }

        // Only report an error if this name doesn't start with an `_`, but still report it as being a duplicate of
        // another argument, for the purpose of mangling. The Ruby VM silences these errors.
        if (this_name.shortName(gs_)[0] != '_') {
            error(ruby_parser::dclass::DuplicateArgument, this_loc, this_name.toString(gs_));
        }

        return true;
    }

    void checkDuplicatePatternVariable(std::string name, core::LocOffsets loc) {
        ENFORCE(name.size() > 0, "Empty pattern variable name");
        if (name[0] == '_') {
            return;
        }

        if (driver_->pattern_variables.declared(name)) {
            error_without_recovery(ruby_parser::dclass::PatternDuplicateVariable, loc, name);
        }

        driver_->pattern_variables.declare(name);
    }

    void checkDuplicatePatternKey(std::string name, core::LocOffsets loc) {
        if (driver_->pattern_hash_keys.declared(name)) {
            error_without_recovery(ruby_parser::dclass::PatternDuplicateKey, loc, name);
        }

        driver_->pattern_hash_keys.declare(name);
    }

    void checkEndlessSetter(std::string name, core::LocOffsets loc) {
        if (name != "===" && name != "==" && name != "!=" && name != "<=" && name != ">=" &&
            name[name.length() - 1] == '=') {
            error_without_recovery(ruby_parser::dclass::EndlessSetter, loc);
        }
    }

    void checkLVarName(std::string name, core::LocOffsets loc) {
        std::regex lvar_regex("^[a-z_][a-zA-Z0-9_]*$");
        if (!std::regex_match(name, lvar_regex)) {
            error_without_recovery(ruby_parser::dclass::PatternLVarName, loc, name);
        }
    }

    std::string collapseSymbolStrings(sorbet::parser::NodeVec *parts, core::LocOffsets loc) {
        std::string res;
        for (auto &p : *parts) {
            if (auto *s = parser::cast_node<String>(p.get())) {
                res += s->val.show(gs_);
            } else if (auto *d = parser::cast_node<DString>(p.get())) {
                res += collapseSymbolStrings(&d->nodes, loc);
            } else if (auto *d = parser::cast_node<DSymbol>(p.get())) {
                res += collapseSymbolStrings(&d->nodes, loc);
            } else if (auto *b = parser::cast_node<Begin>(p.get())) {
                res += collapseSymbolStrings(&b->stmts, loc);
            } else {
                error_without_recovery(ruby_parser::dclass::PatternInterpInVarName, loc);
            }
        }
        return res;
    }

    bool isLiteralNode(parser::Node &node) {
        return parser::isa_node<Integer>(&node) || parser::isa_node<String>(&node) ||
               parser::isa_node<DString>(&node) || parser::isa_node<Symbol>(&node) ||
               parser::isa_node<DSymbol>(&node) || parser::isa_node<Regexp>(&node) || parser::isa_node<Array>(&node) ||
               parser::isa_node<Hash>(&node);
    }

    void checkAssignmentToNumberedParameters(std::string_view name, core::LocOffsets loc) {
        if (driver_->lex.context.allowNumparams && isNumberedParameterName(name) &&
            driver_->numparam_stack.seen_numparams()) {
            core::Loc location = core::Loc(file_, loc);
            if (auto e = gs_.beginIndexerError(location, core::errors::Parser::AssignmentToNumparamError)) {
                e.setHeader("cannot assign to numbered parameter `{}`", name);
                e.addErrorNote("Reserved numbered parameter names are not allowed starting with Ruby 3.0. Use `{}` to "
                               "disable this check",
                               "--suppress-error-code=2004");
            }
        } else {
            checkReservedForNumberedParameters(name, loc);
        }
    }

    void checkReservedForNumberedParameters(std::string_view name, core::LocOffsets loc) {
        if (isNumberedParameterName(name)) {
            core::Loc location = core::Loc(file_, loc);

            if (auto e = gs_.beginIndexerError(location, core::errors::Parser::ReservedForNumparamError)) {
                std::string replacement = fmt::format("arg{}", name[1]);

                e.setHeader("{} is reserved for numbered parameter", name);
                e.addAutocorrect(
                    core::AutocorrectSuggestion{fmt::format("Replace `{}` with `{}`", name, replacement),
                                                {core::AutocorrectSuggestion::Edit{location, replacement}}});
                e.addErrorNote("Reserved numbered parameter names are not allowed starting with Ruby 3.0. Use {} to "
                               "disable this check",
                               "--suppress-error-code=2002");
            }
        }
    }

    bool isNumberedParameterName(std::string_view name) {
        return name.length() == 2 && name[0] == '_' && name[1] >= '1' && name[1] <= '9';
    }
};

Builder::Builder(GlobalState &gs, core::FileRef file) : impl_(new Builder::Impl(gs, file)) {}
Builder::~Builder() = default;

}; // namespace sorbet::parser

namespace {

using sorbet::parser::Builder;
using sorbet::parser::Node;

Builder::Impl *cast_builder(SelfPtr builder) {
    return const_cast<Builder::Impl *>(reinterpret_cast<const Builder::Impl *>(builder));
}

NodePtr accessible(SelfPtr builder, NodePtr node) {
    auto build = cast_builder(builder);
    return build->accessible(takeNode(std::move(node)));
}

NodePtr alias(SelfPtr builder, const token *alias, NodePtr to, NodePtr from) {
    auto build = cast_builder(builder);
    return build->alias(alias, takeNode(std::move(to)), takeNode(std::move(from)));
}

NodePtr arg(SelfPtr builder, const token *name) {
    auto build = cast_builder(builder);
    return build->arg(name);
}

NodePtr args(SelfPtr builder, const token *begin, node_list *args, const token *end, bool check_args) {
    auto build = cast_builder(builder);
    return build->args(begin, build->convertNodeList(args), end, check_args);
}

NodePtr array(SelfPtr builder, const token *begin, node_list *elements, const token *end) {
    auto build = cast_builder(builder);
    return build->array(begin, build->convertNodeList(elements), end);
}

NodePtr array_pattern(SelfPtr builder, const token *begin, node_list *elements, const token *end) {
    auto build = cast_builder(builder);
    return build->array_pattern(begin, build->convertNodeList(elements), end);
}

NodePtr assign(SelfPtr builder, NodePtr lhs, const token *eql, NodePtr rhs) {
    auto build = cast_builder(builder);
    return build->assign(takeNode(std::move(lhs)), eql, takeNode(std::move(rhs)));
}

NodePtr assignable(SelfPtr builder, NodePtr node) {
    auto build = cast_builder(builder);
    return build->assignable(takeNode(std::move(node)));
}

NodePtr associate(SelfPtr builder, const token *begin, node_list *pairs, const token *end) {
    auto build = cast_builder(builder);
    return build->associate(begin, build->convertNodeList(pairs), end);
}

NodePtr assoc_error(SelfPtr builder, const token *label, const token *fcall) {
    auto build = cast_builder(builder);
    return build->assoc_error(label, fcall);
}

NodePtr attrAsgn(SelfPtr builder, NodePtr receiver, const token *dot, const token *selector, bool masgn) {
    auto build = cast_builder(builder);
    return build->attrAsgn(takeNode(std::move(receiver)), dot, selector, masgn);
}

NodePtr backRef(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->backRef(tok);
}

NodePtr begin(SelfPtr builder, const token *begin, NodePtr body, const token *end) {
    auto build = cast_builder(builder);
    return build->begin(begin, takeNode(std::move(body)), end);
}

NodePtr beginBody(SelfPtr builder, NodePtr body, node_list *rescueBodies, const token *elseTok, NodePtr else_,
                  const token *ensure_tok, NodePtr ensure) {
    auto build = cast_builder(builder);
    return build->beginBody(takeNode(std::move(body)), build->convertNodeList(rescueBodies), elseTok,
                            takeNode(std::move(else_)), ensure_tok, takeNode(std::move(ensure)));
}

NodePtr beginKeyword(SelfPtr builder, const token *begin, NodePtr body, const token *end) {
    auto build = cast_builder(builder);
    return build->beginKeyword(begin, takeNode(std::move(body)), end);
}

NodePtr binaryOp(SelfPtr builder, NodePtr receiver, const token *oper, NodePtr arg) {
    auto build = cast_builder(builder);
    return build->binaryOp(takeNode(std::move(receiver)), oper, takeNode(std::move(arg)));
}

NodePtr block(SelfPtr builder, NodePtr methodCall, const token *begin, NodePtr args, NodePtr body, const token *end) {
    auto build = cast_builder(builder);
    return build->block(takeNode(std::move(methodCall)), begin, takeNode(std::move(args)), takeNode(std::move(body)),
                        end);
}

NodePtr blockPass(SelfPtr builder, const token *amper, NodePtr arg) {
    auto build = cast_builder(builder);
    return build->blockPass(amper, takeNode(std::move(arg)));
}

NodePtr blockarg(SelfPtr builder, const token *amper, const token *name) {
    auto build = cast_builder(builder);
    return build->blockarg(amper, name);
}

NodePtr callLambda(SelfPtr builder, const token *lambda) {
    auto build = cast_builder(builder);
    return build->callLambda(lambda);
}

NodePtr call_method(SelfPtr builder, NodePtr receiver, const token *dot, const token *selector, const token *lparen,
                    node_list *args, const token *rparen) {
    auto build = cast_builder(builder);
    return build->call_method(takeNode(std::move(receiver)), dot, selector, lparen, build->convertNodeList(args),
                              rparen);
}

NodePtr call_method_error(SelfPtr builder, NodePtr receiver, const token *dot) {
    auto build = cast_builder(builder);
    return build->call_method_error(takeNode(std::move(receiver)), dot);
}

NodePtr case_(SelfPtr builder, const token *case_, NodePtr expr, node_list *whenBodies, const token *elseTok,
              NodePtr elseBody, const token *end) {
    auto build = cast_builder(builder);
    return build->case_(case_, takeNode(std::move(expr)), build->convertNodeList(whenBodies), elseTok,
                        takeNode(std::move(elseBody)), end);
}

NodePtr case_error(SelfPtr builder, const token *case_, NodePtr cond, const token *end) {
    auto build = cast_builder(builder);
    return build->case_error(case_, takeNode(std::move(cond)), end);
}

NodePtr case_match(SelfPtr builder, const token *case_, NodePtr expr, node_list *inBodies, const token *elseTok,
                   NodePtr elseBody, const token *end) {
    auto build = cast_builder(builder);
    return build->case_match(case_, takeNode(std::move(expr)), build->convertNodeList(inBodies), elseTok,
                             takeNode(std::move(elseBody)), end);
}

NodePtr character(SelfPtr builder, const token *char_) {
    auto build = cast_builder(builder);
    return build->character(char_);
}

NodePtr complex(SelfPtr builder, const token *tok) {
    // The token can include include an 'r' suffix (e.g. "1r" for `1ri`),
    // which later gets stripped out during desugar.
    auto build = cast_builder(builder);
    return build->complex(tok);
}

NodePtr compstmt(SelfPtr builder, node_list *node) {
    auto build = cast_builder(builder);
    return build->compstmt(build->convertNodeList(node));
}

NodePtr condition(SelfPtr builder, const token *cond_tok, NodePtr cond, const token *then, NodePtr ifTrue,
                  const token *else_, NodePtr ifFalse, const token *end) {
    auto build = cast_builder(builder);
    return build->condition(cond_tok, takeNode(std::move(cond)), then, takeNode(std::move(ifTrue)), else_,
                            takeNode(std::move(ifFalse)), end);
}

NodePtr conditionMod(SelfPtr builder, NodePtr ifTrue, NodePtr ifFalse, NodePtr cond) {
    auto build = cast_builder(builder);
    return build->conditionMod(takeNode(std::move(ifTrue)), takeNode(std::move(ifFalse)), takeNode(std::move(cond)));
}

NodePtr const_(SelfPtr builder, const token *name) {
    auto build = cast_builder(builder);
    return build->const_(name);
}

NodePtr constFetch(SelfPtr builder, NodePtr scope, const token *colon, const token *name) {
    auto build = cast_builder(builder);
    return build->constFetch(takeNode(std::move(scope)), colon, name);
}

NodePtr constFetchError(SelfPtr builder, NodePtr scope, const token *colon) {
    auto build = cast_builder(builder);
    return build->constFetchError(takeNode(std::move(scope)), colon);
}

NodePtr const_pattern(SelfPtr builder, NodePtr const_, const token *begin, NodePtr pattern, const token *end) {
    auto build = cast_builder(builder);
    return build->const_pattern(takeNode(std::move(const_)), begin, takeNode(std::move(pattern)), end);
}

NodePtr constGlobal(SelfPtr builder, const token *colon, const token *name) {
    auto build = cast_builder(builder);
    return build->constGlobal(colon, name);
}

NodePtr constOpAssignable(SelfPtr builder, NodePtr node) {
    auto build = cast_builder(builder);
    return build->constOpAssignable(takeNode(std::move(node)));
}

NodePtr cvar(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->cvar(tok);
}

NodePtr dedentString(SelfPtr builder, NodePtr node, size_t dedentLevel) {
    auto build = cast_builder(builder);
    return build->dedentString(takeNode(std::move(node)), dedentLevel);
}

NodePtr def_class(SelfPtr builder, const token *class_, NodePtr name, const token *lt_, NodePtr superclass,
                  NodePtr body, const token *end_) {
    auto build = cast_builder(builder);
    return build->def_class(class_, takeNode(std::move(name)), lt_, takeNode(std::move(superclass)),
                            takeNode(std::move(body)), end_);
}

NodePtr defMethod(SelfPtr builder, NodePtr defHead, NodePtr args, NodePtr body, const token *end) {
    auto build = cast_builder(builder);
    return build->defMethod(takeNode(std::move(defHead)), takeNode(std::move(args)), takeNode(std::move(body)), end);
}

NodePtr defModule(SelfPtr builder, const token *module, NodePtr name, NodePtr body, const token *end_) {
    auto build = cast_builder(builder);
    return build->defModule(module, takeNode(std::move(name)), takeNode(std::move(body)), end_);
}

NodePtr defnHead(SelfPtr builder, const token *def, const token *name) {
    auto build = cast_builder(builder);
    return build->defnHead(def, name);
}

NodePtr defnHeadError(SelfPtr builder, const token *def) {
    auto build = cast_builder(builder);
    return build->defnHeadError(def);
}

NodePtr def_sclass(SelfPtr builder, const token *class_, const token *lshft_, NodePtr expr, NodePtr body,
                   const token *end_) {
    auto build = cast_builder(builder);
    return build->def_sclass(class_, lshft_, takeNode(std::move(expr)), takeNode(std::move(body)), end_);
}

NodePtr defsHead(SelfPtr builder, const token *def, NodePtr definee, const token *dot, const token *name) {
    auto build = cast_builder(builder);
    return build->defsHead(def, takeNode(std::move(definee)), dot, name);
}

NodePtr defsHeadError(SelfPtr builder, const token *def, NodePtr definee, const token *dot) {
    auto build = cast_builder(builder);
    return build->defsHeadError(def, takeNode(std::move(definee)), dot);
}

NodePtr defEndlessMethod(SelfPtr builder, NodePtr defHead, NodePtr args, const token *equal, NodePtr body) {
    auto build = cast_builder(builder);
    return build->defEndlessMethod(takeNode(std::move(defHead)), takeNode(std::move(args)), equal,
                                   takeNode(std::move(body)));
}

NodePtr defEndlessSingleton(SelfPtr builder, NodePtr defHead, NodePtr args, const token *equal, NodePtr body) {
    auto build = cast_builder(builder);
    return build->defEndlessSingleton(takeNode(std::move(defHead)), takeNode(std::move(args)), equal,
                                      takeNode(std::move(body)));
}

NodePtr defSingleton(SelfPtr builder, NodePtr defHead, NodePtr args, NodePtr body, const token *end) {
    auto build = cast_builder(builder);
    return build->defSingleton(takeNode(std::move(defHead)), takeNode(std::move(args)), takeNode(std::move(body)), end);
}

NodePtr empty_else(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->empty_else(tok);
}

NodePtr encodingLiteral(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->encodingLiteral(tok);
}

NodePtr error_node(SelfPtr builder, size_t begin, size_t end) {
    auto build = cast_builder(builder);
    return build->error_node(begin, end);
}

NodePtr false_(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->false_(tok);
}

NodePtr find_pattern(SelfPtr builder, const token *lbrack_t, node_list *elements, const token *rbrack_t) {
    auto build = cast_builder(builder);
    return build->find_pattern(lbrack_t, build->convertNodeList(elements), rbrack_t);
}

NodePtr fileLiteral(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->fileLiteral(tok);
}

NodePtr float_(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->float_(tok);
}

NodePtr floatComplex(SelfPtr builder, const token *tok) {
    // The token can include include an 'r' suffix (e.g. "1r" for `1ri`),
    // which later gets stripped out during desugar.
    auto build = cast_builder(builder);
    return build->floatComplex(tok);
}

NodePtr for_(SelfPtr builder, const token *for_, NodePtr iterator, const token *in_, NodePtr iteratee, const token *do_,
             NodePtr body, const token *end) {
    auto build = cast_builder(builder);
    return build->for_(for_, takeNode(std::move(iterator)), in_, takeNode(std::move(iteratee)), do_,
                       takeNode(std::move(body)), end);
}

NodePtr forward_arg(SelfPtr builder, const token *begin, const token *dots, const token *end) {
    auto build = cast_builder(builder);
    return build->forward_arg(begin, dots, end);
}

NodePtr forwarded_args(SelfPtr builder, const token *dots) {
    auto build = cast_builder(builder);
    return build->forwarded_args(dots);
}

NodePtr forwarded_restarg(SelfPtr builder, const token *star) {
    auto build = cast_builder(builder);
    return build->forwarded_restarg(star);
}

NodePtr forwarded_kwrestarg(SelfPtr builder, const token *dstar) {
    auto build = cast_builder(builder);
    return build->forwarded_kwrestarg(dstar);
}

NodePtr gvar(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->gvar(tok);
}

NodePtr hash_pattern(SelfPtr builder, const token *begin, node_list *kwargs, const token *end) {
    auto build = cast_builder(builder);
    return build->hash_pattern(begin, build->convertNodeList(kwargs), end);
}

NodePtr if_guard(SelfPtr builder, const token *tok, NodePtr ifBody) {
    auto build = cast_builder(builder);
    return build->if_guard(tok, takeNode(std::move(ifBody)));
}

NodePtr ident(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->ident(tok);
}

NodePtr in_pattern(SelfPtr builder, const token *tok, NodePtr pattern, NodePtr guard, const token *thenToken,
                   NodePtr body) {
    auto build = cast_builder(builder);
    return build->in_pattern(tok, takeNode(std::move(pattern)), takeNode(std::move(guard)), thenToken,
                             takeNode(std::move(body)));
}

NodePtr index(SelfPtr builder, NodePtr receiver, const token *lbrack, node_list *indexes, const token *rbrack) {
    auto build = cast_builder(builder);
    return build->index(takeNode(std::move(receiver)), lbrack, build->convertNodeList(indexes), rbrack);
}

NodePtr indexAsgn(SelfPtr builder, NodePtr receiver, const token *lbrack, node_list *indexes, const token *rbrack) {
    auto build = cast_builder(builder);
    return build->indexAsgn(takeNode(std::move(receiver)), lbrack, build->convertNodeList(indexes), rbrack);
}

NodePtr integer(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->integer(tok);
}

NodePtr itparams(SelfPtr builder, const token *tok, node_list *declaringNodes) {
    auto build = cast_builder(builder);
    return build->itparams(tok, build->convertNodeList(declaringNodes));
}

NodePtr ivar(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->ivar(tok);
}

NodePtr keywordBreak(SelfPtr builder, const token *keyword, const token *lparen, node_list *args, const token *rparen) {
    auto build = cast_builder(builder);
    return build->keywordBreak(keyword, lparen, build->convertNodeList(args), rparen);
}

NodePtr keywordDefined(SelfPtr builder, const token *keyword, const token *lparen, NodePtr arg, const token *rparen) {
    auto build = cast_builder(builder);
    return build->keywordDefined(keyword, lparen, takeNode(std::move(arg)), rparen);
}

NodePtr keywordNext(SelfPtr builder, const token *keyword, const token *lparen, node_list *args, const token *rparen) {
    auto build = cast_builder(builder);
    return build->keywordNext(keyword, lparen, build->convertNodeList(args), rparen);
}

NodePtr keywordRedo(SelfPtr builder, const token *keyword) {
    auto build = cast_builder(builder);
    return build->keywordRedo(keyword);
}

NodePtr keywordRetry(SelfPtr builder, const token *keyword) {
    auto build = cast_builder(builder);
    return build->keywordRetry(keyword);
}

NodePtr keywordReturn(SelfPtr builder, const token *keyword, const token *lparen, node_list *args,
                      const token *rparen) {
    auto build = cast_builder(builder);
    return build->keywordReturn(keyword, lparen, build->convertNodeList(args), rparen);
}

NodePtr keywordSuper(SelfPtr builder, const token *keyword, const token *lparen, node_list *args, const token *rparen) {
    auto build = cast_builder(builder);
    return build->keywordSuper(keyword, lparen, build->convertNodeList(args), rparen);
}

NodePtr keywordYield(SelfPtr builder, const token *keyword, const token *lparen, node_list *args, const token *rparen) {
    auto build = cast_builder(builder);
    return build->keywordYield(keyword, lparen, build->convertNodeList(args), rparen);
}

NodePtr keywordZsuper(SelfPtr builder, const token *keyword) {
    auto build = cast_builder(builder);
    return build->keywordZsuper(keyword);
}

NodePtr kwarg(SelfPtr builder, const token *name) {
    auto build = cast_builder(builder);
    return build->kwarg(name);
}

NodePtr kwoptarg(SelfPtr builder, const token *name, NodePtr value) {
    auto build = cast_builder(builder);
    return build->kwoptarg(name, takeNode(std::move(value)));
}

NodePtr kwnilarg(SelfPtr builder, NodePtr node) {
    auto build = cast_builder(builder);
    return build->kwnilarg(takeNode(std::move(node)));
}

NodePtr kwrestarg(SelfPtr builder, const token *dstar, const token *name) {
    auto build = cast_builder(builder);
    return build->kwrestarg(dstar, name);
}

NodePtr kwsplat(SelfPtr builder, const token *dstar, NodePtr arg) {
    auto build = cast_builder(builder);
    return build->kwsplat(dstar, takeNode(std::move(arg)));
}

NodePtr line_literal(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->line_literal(tok);
}

NodePtr logicalAnd(SelfPtr builder, NodePtr lhs, const token *op, NodePtr rhs) {
    auto build = cast_builder(builder);
    return build->logicalAnd(takeNode(std::move(lhs)), op, takeNode(std::move(rhs)));
}

NodePtr logicalOr(SelfPtr builder, NodePtr lhs, const token *op, NodePtr rhs) {
    auto build = cast_builder(builder);
    return build->logicalOr(takeNode(std::move(lhs)), op, takeNode(std::move(rhs)));
}

NodePtr loopUntil(SelfPtr builder, const token *keyword, NodePtr cond, const token *do_, NodePtr body,
                  const token *end) {
    auto build = cast_builder(builder);
    return build->loopUntil(keyword, takeNode(std::move(cond)), do_, takeNode(std::move(body)), end);
}

NodePtr loopUntil_mod(SelfPtr builder, NodePtr body, NodePtr cond) {
    auto build = cast_builder(builder);
    return build->loopUntil_mod(takeNode(std::move(body)), takeNode(std::move(cond)));
}

NodePtr loop_while(SelfPtr builder, const token *keyword, NodePtr cond, const token *do_, NodePtr body,
                   const token *end) {
    auto build = cast_builder(builder);
    return build->loop_while(keyword, takeNode(std::move(cond)), do_, takeNode(std::move(body)), end);
}

NodePtr loop_while_mod(SelfPtr builder, NodePtr body, NodePtr cond) {
    auto build = cast_builder(builder);
    return build->loop_while_mod(takeNode(std::move(body)), takeNode(std::move(cond)));
}

NodePtr match_alt(SelfPtr builder, NodePtr left, const token *pipe, NodePtr right) {
    auto build = cast_builder(builder);
    return build->match_alt(takeNode(std::move(left)), pipe, takeNode(std::move(right)));
}

NodePtr match_as(SelfPtr builder, NodePtr value, const token *assoc, NodePtr as) {
    auto build = cast_builder(builder);
    return build->match_as(takeNode(std::move(value)), assoc, takeNode(std::move(as)));
}

NodePtr match_label(SelfPtr builder, NodePtr label) {
    auto build = cast_builder(builder);
    return build->match_label(takeNode(std::move(label)));
}

NodePtr match_pattern(SelfPtr builder, NodePtr lhs, const token *tok, NodePtr rhs) {
    auto build = cast_builder(builder);
    return build->match_pattern(takeNode(std::move(lhs)), tok, takeNode(std::move(rhs)));
}

NodePtr match_pattern_p(SelfPtr builder, NodePtr lhs, const token *tok, NodePtr rhs) {
    auto build = cast_builder(builder);
    return build->match_pattern_p(takeNode(std::move(lhs)), tok, takeNode(std::move(rhs)));
}

NodePtr match_nil_pattern(SelfPtr builder, const token *dstar, const token *nil) {
    auto build = cast_builder(builder);
    return build->match_nil_pattern(dstar, nil);
}

NodePtr match_op(SelfPtr builder, NodePtr receiver, const token *oper, NodePtr arg) {
    auto build = cast_builder(builder);
    return build->match_op(takeNode(std::move(receiver)), oper, takeNode(std::move(arg)));
}

NodePtr match_pair(SelfPtr builder, NodePtr label, NodePtr value) {
    auto build = cast_builder(builder);
    return build->match_pair(takeNode(std::move(label)), takeNode(std::move(value)));
}

NodePtr match_rest(SelfPtr builder, const token *star, const token *name) {
    auto build = cast_builder(builder);
    return build->match_rest(star, name);
}

NodePtr match_var(SelfPtr builder, const token *name) {
    auto build = cast_builder(builder);
    return build->match_var(name);
}

NodePtr match_with_trailing_comma(SelfPtr builder, NodePtr match) {
    auto build = cast_builder(builder);
    return build->match_with_trailing_comma(takeNode(std::move(match)));
}

NodePtr multi_assign(SelfPtr builder, NodePtr mlhs, NodePtr rhs) {
    auto build = cast_builder(builder);
    return build->multi_assign(takeNode(std::move(mlhs)), takeNode(std::move(rhs)));
}

NodePtr multi_lhs(SelfPtr builder, const token *begin, node_list *items, const token *end) {
    auto build = cast_builder(builder);
    return build->multi_lhs(begin, build->convertNodeList(items), end);
}

NodePtr multi_lhs1(SelfPtr builder, const token *begin, NodePtr item, const token *end) {
    auto build = cast_builder(builder);
    return build->multi_lhs1(begin, takeNode(std::move(item)), end);
}

NodePtr nil(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->nil(tok);
}

NodePtr not_op(SelfPtr builder, const token *not_, const token *begin, NodePtr receiver, const token *end) {
    auto build = cast_builder(builder);
    return build->not_op(not_, begin, takeNode(std::move(receiver)), end);
}

NodePtr nth_ref(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->nth_ref(tok);
}

NodePtr numparams(SelfPtr builder, const token *tok, node_list *declaringNodes) {
    auto build = cast_builder(builder);
    return build->numparams(tok, build->convertNodeList(declaringNodes));
}

NodePtr numblock(SelfPtr builder, NodePtr methodCall, const token *begin, NodePtr args, NodePtr body,
                 const token *end) {
    auto build = cast_builder(builder);
    return build->block(takeNode(std::move(methodCall)), begin, takeNode(std::move(args)), takeNode(std::move(body)),
                        end);
}

NodePtr op_assign(SelfPtr builder, NodePtr lhs, const token *op, NodePtr rhs) {
    auto build = cast_builder(builder);
    return build->op_assign(takeNode(std::move(lhs)), op, takeNode(std::move(rhs)));
}

NodePtr optarg_(SelfPtr builder, const token *name, const token *eql, NodePtr value) {
    auto build = cast_builder(builder);
    return build->optarg_(name, eql, takeNode(std::move(value)));
}

NodePtr p_ident(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->p_ident(tok);
}

NodePtr pair(SelfPtr builder, NodePtr key, const token *assoc, NodePtr value) {
    auto build = cast_builder(builder);
    return build->pair(takeNode(std::move(key)), assoc, takeNode(std::move(value)));
}

NodePtr pair_keyword(SelfPtr builder, const token *key, NodePtr value) {
    auto build = cast_builder(builder);
    return build->pair_keyword(key, takeNode(std::move(value)));
}

NodePtr pair_label(SelfPtr builder, const token *key) {
    auto build = cast_builder(builder);
    return build->pair_label(key);
}

NodePtr pair_quoted(SelfPtr builder, const token *begin, node_list *parts, const token *end, NodePtr value) {
    auto build = cast_builder(builder);
    return build->pair_quoted(begin, build->convertNodeList(parts), end, takeNode(std::move(value)));
}

NodePtr pin(SelfPtr builder, const token *tok, NodePtr var) {
    auto build = cast_builder(builder);
    return build->pin(tok, takeNode(std::move(var)));
}

NodePtr postexe(SelfPtr builder, const token *begin, NodePtr node, const token *rbrace) {
    auto build = cast_builder(builder);
    return build->postexe(begin, takeNode(std::move(node)), rbrace);
}

NodePtr preexe(SelfPtr builder, const token *begin, NodePtr node, const token *rbrace) {
    auto build = cast_builder(builder);
    return build->preexe(begin, takeNode(std::move(node)), rbrace);
}

NodePtr procarg0(SelfPtr builder, NodePtr arg) {
    auto build = cast_builder(builder);
    return build->procarg0(takeNode(std::move(arg)));
}

NodePtr range_exclusive(SelfPtr builder, NodePtr lhs, const token *oper, NodePtr rhs) {
    auto build = cast_builder(builder);
    return build->range_exclusive(takeNode(std::move(lhs)), oper, takeNode(std::move(rhs)));
}

NodePtr range_inclusive(SelfPtr builder, NodePtr lhs, const token *oper, NodePtr rhs) {
    auto build = cast_builder(builder);
    return build->range_inclusive(takeNode(std::move(lhs)), oper, takeNode(std::move(rhs)));
}

NodePtr rational(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->rational(tok);
}

NodePtr regexp_compose(SelfPtr builder, const token *begin, node_list *parts, const token *end, NodePtr options) {
    auto build = cast_builder(builder);
    return build->regexp_compose(begin, build->convertNodeList(parts), end, takeNode(std::move(options)));
}

NodePtr regexp_options(SelfPtr builder, const token *regopt) {
    auto build = cast_builder(builder);
    return build->regexp_options(regopt);
}

NodePtr rescue_body(SelfPtr builder, const token *rescue, NodePtr excList, const token *assoc, NodePtr excVar,
                    const token *then, NodePtr body) {
    auto build = cast_builder(builder);
    return build->rescue_body(rescue, takeNode(std::move(excList)), assoc, takeNode(std::move(excVar)), then,
                              takeNode(std::move(body)));
}

NodePtr restarg(SelfPtr builder, const token *star, const token *name) {
    auto build = cast_builder(builder);
    return build->restarg(star, name);
}

NodePtr implicit_restarg(SelfPtr builder, const token *trailingComma) {
    auto build = cast_builder(builder);
    return build->implicit_restarg(trailingComma);
}

NodePtr self_(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->self_(tok);
}

NodePtr shadowarg(SelfPtr builder, const token *name) {
    auto build = cast_builder(builder);
    return build->shadowarg(name);
}

NodePtr splat(SelfPtr builder, const token *star, NodePtr arg) {
    auto build = cast_builder(builder);
    return build->splat(star, takeNode(std::move(arg)));
}

NodePtr splat_mlhs(SelfPtr builder, const token *star, NodePtr arg) {
    auto build = cast_builder(builder);
    return build->splat_mlhs(star, takeNode(std::move(arg)));
}

NodePtr string_(SelfPtr builder, const token *string_) {
    auto build = cast_builder(builder);
    return build->string(string_);
}

NodePtr string_compose(SelfPtr builder, const token *begin, node_list *parts, const token *end) {
    auto build = cast_builder(builder);
    return build->string_compose(begin, build->convertNodeList(parts), end);
}

NodePtr string_internal(SelfPtr builder, const token *string_) {
    auto build = cast_builder(builder);
    return build->string_internal(string_);
}

NodePtr symbol(SelfPtr builder, const token *symbol) {
    auto build = cast_builder(builder);
    return build->symbol(symbol);
}

NodePtr symbol_compose(SelfPtr builder, const token *begin, node_list *parts, const token *end) {
    auto build = cast_builder(builder);
    return build->symbol_compose(begin, build->convertNodeList(parts), end);
}

NodePtr symbol_internal(SelfPtr builder, const token *symbol) {
    auto build = cast_builder(builder);
    return build->symbol_internal(symbol);
}

NodePtr symbols_compose(SelfPtr builder, const token *begin, node_list *parts, const token *end) {
    auto build = cast_builder(builder);
    return build->symbols_compose(begin, build->convertNodeList(parts), end);
}

NodePtr ternary(SelfPtr builder, NodePtr cond, const token *question, NodePtr ifTrue, const token *colon,
                NodePtr ifFalse) {
    auto build = cast_builder(builder);
    return build->ternary(takeNode(std::move(cond)), question, takeNode(std::move(ifTrue)), colon,
                          takeNode(std::move(ifFalse)));
}

NodePtr true_(SelfPtr builder, const token *tok) {
    auto build = cast_builder(builder);
    return build->true_(tok);
}

NodePtr truncateBodyStmt(SelfPtr builder, NodePtr body, const token *truncateToken) {
    auto build = cast_builder(builder);
    return build->truncateBodyStmt(takeNode(std::move(body)), truncateToken);
}

NodePtr unary_op(SelfPtr builder, const token *oper, NodePtr receiver) {
    auto build = cast_builder(builder);
    return build->unary_op(oper, takeNode(std::move(receiver)));
}

NodePtr undefMethod(SelfPtr builder, const token *undef, node_list *name_list) {
    auto build = cast_builder(builder);
    return build->undefMethod(undef, build->convertNodeList(name_list));
}

NodePtr unless_guard(SelfPtr builder, const token *unlessGuard, NodePtr unlessBody) {
    auto build = cast_builder(builder);
    return build->unless_guard(unlessGuard, takeNode(std::move(unlessBody)));
}

NodePtr when(SelfPtr builder, const token *when, node_list *patterns, const token *then, NodePtr body) {
    auto build = cast_builder(builder);
    return build->when(when, build->convertNodeList(patterns), then, takeNode(std::move(body)));
}

NodePtr word(SelfPtr builder, node_list *parts) {
    auto build = cast_builder(builder);
    return build->word(build->convertNodeList(parts));
}

NodePtr words_compose(SelfPtr builder, const token *begin, node_list *parts, const token *end) {
    auto build = cast_builder(builder);
    return build->words_compose(begin, build->convertNodeList(parts), end);
}

NodePtr xstring_compose(SelfPtr builder, const token *begin, node_list *parts, const token *end) {
    auto build = cast_builder(builder);
    return build->xstring_compose(begin, build->convertNodeList(parts), end);
}
}; // namespace

namespace sorbet::parser {

unique_ptr<Node> Builder::build(ruby_parser::base_driver *driver, bool trace) const {
    impl_->driver_ = driver;
    return takeNode(driver->parse(impl_.get(), trace));
}

struct ruby_parser::builder Builder::interface = {
    accessible,
    alias,
    arg,
    args,
    array,
    array_pattern,
    assign,
    assignable,
    associate,
    assoc_error,
    attrAsgn,
    backRef,
    begin,
    beginBody,
    beginKeyword,
    binaryOp,
    block,
    blockPass,
    blockarg,
    callLambda,
    call_method,
    call_method_error,
    case_,
    case_error,
    case_match,
    character,
    complex,
    compstmt,
    condition,
    conditionMod,
    const_,
    const_pattern,
    constFetch,
    constFetchError,
    constGlobal,
    constOpAssignable,
    cvar,
    dedentString,
    def_class,
    defEndlessMethod,
    defEndlessSingleton,
    defMethod,
    defModule,
    defnHead,
    defnHeadError,
    def_sclass,
    defsHead,
    defsHeadError,
    defSingleton,
    empty_else,
    encodingLiteral,
    error_node,
    false_,
    find_pattern,
    fileLiteral,
    float_,
    floatComplex,
    for_,
    forward_arg,
    forwarded_args,
    forwarded_restarg,
    forwarded_kwrestarg,
    gvar,
    hash_pattern,
    ident,
    if_guard,
    in_pattern,
    index,
    indexAsgn,
    integer,
    itparams,
    ivar,
    keywordBreak,
    keywordDefined,
    keywordNext,
    keywordRedo,
    keywordRetry,
    keywordReturn,
    keywordSuper,
    keywordYield,
    keywordZsuper,
    kwarg,
    kwoptarg,
    kwnilarg,
    kwrestarg,
    kwsplat,
    line_literal,
    logicalAnd,
    logicalOr,
    loopUntil,
    loopUntil_mod,
    loop_while,
    loop_while_mod,
    match_alt,
    match_as,
    match_label,
    match_pattern,
    match_pattern_p,
    match_nil_pattern,
    match_op,
    match_pair,
    match_rest,
    match_var,
    match_with_trailing_comma,
    multi_assign,
    multi_lhs,
    multi_lhs1,
    nil,
    not_op,
    nth_ref,
    numparams,
    numblock,
    op_assign,
    optarg_,
    p_ident,
    pair,
    pair_keyword,
    pair_label,
    pair_quoted,
    pin,
    postexe,
    preexe,
    procarg0,
    range_exclusive,
    range_inclusive,
    rational,
    regexp_compose,
    regexp_options,
    rescue_body,
    restarg,
    implicit_restarg,
    self_,
    shadowarg,
    splat,
    splat_mlhs,
    string_,
    string_compose,
    string_internal,
    symbol,
    symbol_compose,
    symbol_internal,
    symbols_compose,
    ternary,
    true_,
    truncateBodyStmt,
    unary_op,
    undefMethod,
    unless_guard,
    when,
    word,
    words_compose,
    xstring_compose,
};
} // namespace sorbet::parser
