#include "rbs/CommentsAssociator.h"

#include "absl/strings/match.h"
#include "absl/strings/str_split.h"
#include "core/errors/rewriter.h"
#include "parser/helper.h"
#include "parser/prism/Helpers.h"
#include <algorithm>

using namespace std;
using namespace sorbet::parser::Prism;

namespace sorbet::rbs {

const string_view CommentsAssociator::RBS_PREFIX = "#:";
const string_view CommentsAssociator::ANNOTATION_PREFIX = "# @";
const string_view CommentsAssociator::MULTILINE_RBS_PREFIX = "#|";
const string_view CommentsAssociator::BIND_PREFIX = "#: self as ";

bool isMethodDefSignatureTarget(pm_node_t *node, const parser::Prism::Parser &parser, const core::GlobalState &gs) {
    if (parser.isMethodDefModifierCall(node, gs)) {
        return true;
    }

    auto *call = down_cast<pm_call_node_t>(node);
    if (call == nullptr || call->receiver != nullptr || call->arguments == nullptr ||
        call->arguments->arguments.size != 1 || parser.resolveConstant(call->name) != "module_function") {
        return false;
    }

    return isa_node<pm_def_node>(call->arguments->arguments.nodes[0]);
}

namespace {

// Static regex patterns to avoid recompilation
const regex TYPE_ALIAS_PATTERN("^#: type\\s*([a-z][A-Za-z0-9_]*)\\s*=\\s*([^\\n]*)$");
const regex HEREDOC_PATTERN("\\s*=?\\s*<<(-|~)[^,\\s\\n#]+(,\\s*<<(-|~)[^,\\s\\n#]+)*");
const regex absurdCommentPattern("^#:\\s*absurd\\s*(?:\\(|#|$)");

constexpr std::string_view TYPE_ALIAS_PREFIX = "type ";

// Custom deleter for pm_node_list_t that calls pm_node_list_free
inline constexpr auto prismNodeListFree = [](pm_node_list_t *list) {
    if (list) {
        pm_node_list_free(list);
    }
};

// A unique_ptr for pm_node_list_t that automatically frees the list
using PrismNodeListPtr = std::unique_ptr<pm_node_list_t, decltype(prismNodeListFree)>;

/**
 * Insert a node into a pm_node_list_t at a specific index.
 * The node is first appended to the end, then rotated into position.
 */
void insertNodeAtIndex(pm_node_list_t &nodes, pm_node_t *node, size_t index) {
    pm_node_list_append(&nodes, node);
    std::rotate(&nodes.nodes[index], &nodes.nodes[nodes.size - 1], &nodes.nodes[nodes.size]);
}

/**
 * Check if the given range is the start of a heredoc assignment `= <<~FOO` and return the position of the end of the
 * heredoc marker.
 *
 * Returns nullopt if no heredoc marker is found.
 */
optional<uint32_t> hasHeredocMarker(const core::Context &ctx, uint32_t fromPos, uint32_t toPos) {
    auto sourceStr = ctx.file.data(ctx).source().substr(fromPos, toPos - fromPos);
    if (regex_search(sourceStr.begin(), sourceStr.end(), HEREDOC_PATTERN)) {
        return toPos;
    }

    return nullopt;
}

// The helpers below mirror the checks in `Minitest::run` and `runSingle` (rewriter/Minitest.cc) that decide which calls
// become classes, modules, and methods. A signature comment attached to a `let` that the rewriter leaves alone would
// become a stray `sig`, which the resolver attaches to whatever method definition comes next.

// Matches the receivers that `isSelfReference` accepts. Safe navigation desugars into a conditional, not a send.
bool hasSelfReceiver(pm_call_node_t *call) {
    return (call->receiver == nullptr || isa_node<pm_self_node_t>(call->receiver)) &&
           !PM_NODE_FLAG_P(call, PM_CALL_NODE_FLAGS_SAFE_NAVIGATION);
}

// Matches `RSpec` and `::RSpec`, like `isRSpec`.
bool hasRSpecReceiver(pm_call_node_t *call, const parser::Prism::Parser &parser) {
    if (call->receiver == nullptr || PM_NODE_FLAG_P(call, PM_CALL_NODE_FLAGS_SAFE_NAVIGATION)) {
        return false;
    }

    if (auto *constant = down_cast<pm_constant_read_node_t>(call->receiver)) {
        return parser.resolveConstant(constant->name) == "RSpec";
    }

    auto *path = down_cast<pm_constant_path_node_t>(call->receiver);
    return path != nullptr && path->parent == nullptr && parser.resolveConstant(path->name) == "RSpec";
}

// Counts positional arguments the way desugaring does for `numPosArgs`. Returns nullopt for splats and `...`, which
// desugar to `<call-with-splat>`.
optional<size_t> positionalArgCount(pm_call_node_t *call) {
    auto *args = call->arguments;
    if (args == nullptr) {
        return 0;
    }

    if (PM_NODE_FLAG_P(args, PM_ARGUMENTS_NODE_FLAGS_CONTAINS_SPLAT) ||
        PM_NODE_FLAG_P(args, PM_ARGUMENTS_NODE_FLAGS_CONTAINS_FORWARDING)) {
        return nullopt;
    }

    auto count = args->arguments.size;
    if (count == 0) {
        return 0;
    }

    // A trailing hash holds keyword arguments only if all of its keys are symbols or `**` splats. Otherwise it's a
    // positional argument.
    if (auto *hash = down_cast<pm_keyword_hash_node_t>(args->arguments.nodes[count - 1])) {
        auto elements = absl::MakeSpan(hash->elements.nodes, hash->elements.size);
        auto isKwargs = PM_NODE_FLAG_P(hash, PM_KEYWORD_HASH_NODE_FLAGS_SYMBOL_KEYS) ||
                        absl::c_all_of(elements, [](pm_node_t *element) {
                            if (auto *pair = down_cast<pm_assoc_node_t>(element)) {
                                return isa_node_nullable<pm_symbol_node_t>(pair->key);
                            }
                            return isa_node<pm_assoc_splat_node_t>(element);
                        });
        if (isKwargs) {
            count--;
        }
    }

    return count;
}

// Matches `block->params.empty()` after desugaring, which is also true for an empty `||`. Block-local variables
// desugar to parameters.
bool hasNoBlockParameters(pm_block_node_t *block) {
    if (block->parameters == nullptr) {
        return true;
    }

    auto *params = down_cast<pm_block_parameters_node_t>(block->parameters);
    return params != nullptr && params->parameters == nullptr && params->locals.size == 0;
}

// Returns true for a `describe`- or `shared_examples`-style call whose block the Minitest rewriter turns into a class
// or module body, rewriting the `let` calls directly inside it.
bool isRewrittenExampleGroup(pm_call_node_t *call, const parser::Prism::Parser &parser, const core::GlobalState &gs,
                             bool insideDescribe) {
    auto *block = down_cast<pm_block_node_t>(call->block);
    if (block == nullptr) {
        return false;
    }

    auto recvIsRSpec = hasRSpecReceiver(call, parser);
    if (!recvIsRSpec && !hasSelfReceiver(call)) {
        return false;
    }

    auto numPosArgs = positionalArgCount(call);
    if (!numPosArgs.has_value()) {
        return false;
    }

    auto rspecEnabled = gs.cacheSensitiveOptions.rspecRewriterEnabled;
    auto name = parser.resolveConstant(call->name);

    if (name == "describe" || name == "xdescribe" || name == "fdescribe" || name == "context" || name == "xcontext" ||
        name == "fcontext" || name == "example_group") {
        if (recvIsRSpec && !rspecEnabled) {
            return false;
        }

        auto rspecMode = recvIsRSpec || (insideDescribe && rspecEnabled);
        if (rspecMode ? *numPosArgs == 0 : *numPosArgs != 1) {
            return false;
        }

        // `requiresSecondFactor`
        return recvIsRSpec || insideDescribe || (name != "context" && name != "example_group");
    }

    if (name == "shared_examples" || name == "shared_context" || name == "shared_examples_for") {
        // With block parameters, the body is rewritten like a `test_each` body, which doesn't allow `sig`s.
        return rspecEnabled && *numPosArgs > 0 && (recvIsRSpec || insideDescribe) && hasNoBlockParameters(block);
    }

    return false;
}

// Matches the `RSpec.local_context` blocks that `Minitest::run` looks inside for example groups.
bool isRSpecLocalContext(pm_call_node_t *call, const parser::Prism::Parser &parser, const core::GlobalState &gs) {
    return gs.cacheSensitiveOptions.rspecRewriterEnabled && isa_node_nullable<pm_block_node_t>(call->block) &&
           hasRSpecReceiver(call, parser) && positionalArgCount(call).has_value() &&
           parser.resolveConstant(call->name) == "local_context";
}
} // namespace

bool isLetOrSubjectCall(pm_node_t *node, const parser::Prism::Parser &parser) {
    auto *call = down_cast<pm_call_node_t>(node);
    if (call == nullptr || !isa_node_nullable<pm_block_node_t>(call->block) || !hasSelfReceiver(call)) {
        return false;
    }

    auto name = parser.resolveConstant(call->name);
    if (name != "let" && name != "let!" && name != "subject") {
        return false;
    }

    // Like `getLetNameAndDeclLoc`, only `subject` can omit the method name, which must be a symbol or string literal.
    auto numPosArgs = positionalArgCount(call);
    if (!numPosArgs.has_value()) {
        return false;
    }

    if (*numPosArgs == 0) {
        return name == "subject";
    }

    if (*numPosArgs != 1) {
        return false;
    }

    auto *arg = call->arguments->arguments.nodes[0];
    return isa_node<pm_symbol_node_t>(arg) || isa_node<pm_string_node_t>(arg);
}

optional<uint32_t> CommentsAssociator::locateTargetLine(pm_node_t *node) {
    if (node == nullptr) {
        return nullopt;
    }

    switch (PM_NODE_TYPE(node)) {
        case PM_STRING_NODE: {
            auto loc = translateLocation(node->location);
            if (hasHeredocMarker(ctx, loc.beginPos(), loc.endPos())) {
                return posToLine(loc.beginPos());
            }
            break;
        }
        case PM_INTERPOLATED_STRING_NODE: {
            auto loc = translateLocation(node->location);
            if (hasHeredocMarker(ctx, loc.beginPos(), loc.endPos())) {
                return posToLine(loc.beginPos());
            }
            break;
        }
        case PM_ARRAY_NODE: {
            auto *arr = down_cast_nonnull<pm_array_node_t>(node);
            for (size_t i = 0; i < arr->elements.size; i++) {
                if (auto line = locateTargetLine(arr->elements.nodes[i])) {
                    return *line;
                }
            }
            break;
        }
        case PM_CALL_NODE: {
            auto *call = down_cast_nonnull<pm_call_node_t>(node);
            return locateTargetLine(call->receiver);
        }
        default: {
            // No special handling for other node types
            return nullopt;
        }
    }

    return nullopt;
}

core::LocOffsets CommentsAssociator::translateLocation(pm_location_t location) {
    return parser.translateLocation(location);
}

uint32_t CommentsAssociator::posToLine(uint32_t pos) {
    return core::Loc::pos2Detail(ctx.file.data(ctx), pos).line;
}

bool CommentsAssociator::isOnOwnLine(const CommentNode &comment) {
    auto commentBegin = comment.loc.beginPos();
    auto detail = core::Loc::pos2Detail(ctx.file.data(ctx), commentBegin);
    auto lineStart = ctx.file.data(ctx).source().substr(commentBegin - (detail.column - 1), detail.column - 1);
    return lineStart.find_first_not_of(" \t") == std::string_view::npos;
}

void CommentsAssociator::consumeCommentsInsideNode(pm_node_t *node, string_view kind) {
    auto loc = translateLocation(node->location);
    auto beginLine = posToLine(loc.beginPos());
    auto endLine = posToLine(loc.endPos());
    consumeCommentsBetweenLines(beginLine, endLine, kind);
}

void CommentsAssociator::consumeCommentsBetweenLines(int startLine, int endLine, string_view kind) {
    // Find the first comment on or after the startLine
    auto it = commentByLine.begin();
    while (it != commentByLine.end() && it->first < startLine) {
        ++it;
    }
    if (it == commentByLine.end()) {
        return;
    }
    auto startIt = it;

    // Error for any RBS comments between the start and end lines
    while (it != commentByLine.end()) {
        if (it->first < endLine) {
            if (absl::StartsWith(it->second.string, RBS_PREFIX) ||
                absl::StartsWith(it->second.string, MULTILINE_RBS_PREFIX)) {
                if (it->first == startLine) {
                    if (auto e = ctx.beginError(it->second.loc, core::errors::Rewriter::RBSUnusedComment)) {
                        e.setHeader("Unexpected RBS assertion comment found after `{}` declaration", kind);
                    }
                } else {
                    if (auto e = ctx.beginError(it->second.loc, core::errors::Rewriter::RBSUnusedComment)) {
                        e.setHeader("Unexpected RBS assertion comment found in `{}`", kind);
                    }
                }
            }
        } else if (it->first == endLine) {
            if (absl::StartsWith(it->second.string, RBS_PREFIX) ||
                absl::StartsWith(it->second.string, MULTILINE_RBS_PREFIX)) {
                if (auto e = ctx.beginError(it->second.loc, core::errors::Rewriter::RBSAssertionError)) {
                    e.setHeader("Unexpected RBS assertion comment found after `{}` end", kind);
                }
            }
        } else {
            break;
        }
        ++it;
    }
    commentByLine.erase(startIt, it);
}

void CommentsAssociator::consumeOrphanedSignatureComments(int startLine, int endLine) {
    for (auto it = commentByLine.begin(); it != commentByLine.end();) {
        if (it->first <= startLine) {
            ++it;
            continue;
        }
        if (it->first >= endLine) {
            break;
        }
        if (!isOnOwnLine(it->second)) {
            ++it;
            continue;
        }
        if (absl::StartsWith(it->second.string, RBS_PREFIX) ||
            absl::StartsWith(it->second.string, MULTILINE_RBS_PREFIX)) {
            if (auto e = ctx.beginIndexerError(it->second.loc, core::errors::Rewriter::RBSUnusedComment)) {
                e.setHeader("Unused RBS signature comment. No method definition found after it");
            }
        }
        it = commentByLine.erase(it);
    }
}

void CommentsAssociator::consumeCommentsUntilLine(int line) {
    auto it = commentByLine.begin();
    while (it != commentByLine.end()) {
        if (it->first < line) {
            if (absl::StartsWith(it->second.string, RBS_PREFIX) ||
                absl::StartsWith(it->second.string, MULTILINE_RBS_PREFIX)) {
                if (auto e = ctx.beginIndexerError(it->second.loc, core::errors::Rewriter::RBSUnusedComment)) {
                    e.setHeader("Unused RBS signature comment. No method definition found after it");
                }
            }
            ++it;
        } else {
            break;
        }
    }
    commentByLine.erase(commentByLine.begin(), it);
}

void CommentsAssociator::associateAssertionCommentsToNode(pm_node_t *node, bool adjustLocForHeredoc) {
    auto loc = translateLocation(node->location);
    uint32_t targetLine = posToLine(loc.endPos());
    if (adjustLocForHeredoc) {
        if (auto line = locateTargetLine(node)) {
            targetLine = *line;
        }
    }

    vector<CommentNode> comments;

    auto it = commentByLine.find(targetLine);
    if (it != commentByLine.end() && absl::StartsWith(it->second.string, RBS_PREFIX)) {
        comments.emplace_back(it->second);
        commentByLine.erase(it);

        assertionsForNode[node] = move(comments);
    }
}

void CommentsAssociator::associateSignatureCommentsToNode(pm_node_t *node) {
    auto loc = translateLocation(node->location);
    auto nodeStartLine = posToLine(loc.beginPos());

    vector<CommentNode> comments;

    for (auto it = commentByLine.begin(); it != commentByLine.end();) {
        auto commentLine = it->first;

        if (commentLine >= nodeStartLine) {
            break;
        }

        if (absl::StartsWith(it->second.string, RBS_PREFIX) ||
            absl::StartsWith(it->second.string, MULTILINE_RBS_PREFIX) ||
            absl::StartsWith(it->second.string, ANNOTATION_PREFIX)) {
            comments.emplace_back(it->second);
            it = commentByLine.erase(it);
            continue;
        }

        it++;
    }

    signaturesForNode[node] = move(comments);
}

// The Minitest rewriter only looks at the statements directly inside a class body, an `RSpec.local_context` block in a
// class body, or a rewritten `describe` block.
void CommentsAssociator::collectLetSignatureTargets(pm_node_t *body, SpecScope scope) {
    // `Minitest::run` doesn't rewrite anything under autogen.
    if (ctx.state.cacheSensitiveOptions.runningUnderAutogen) {
        return;
    }

    auto *statements = down_cast<pm_statements_node_t>(body);
    if (statements == nullptr) {
        return;
    }

    auto insideDescribe = scope == SpecScope::ExampleGroup;
    for (auto *stmt : absl::MakeSpan(statements->body.nodes, statements->body.size)) {
        auto *call = down_cast<pm_call_node_t>(stmt);
        if (call == nullptr) {
            continue;
        }

        if (insideDescribe && isLetOrSubjectCall(stmt, parser)) {
            letSignatureTargets.insert(stmt);
        } else if (isRewrittenExampleGroup(call, parser, ctx.state, insideDescribe)) {
            auto *block = down_cast_nonnull<pm_block_node_t>(call->block);
            collectLetSignatureTargets(block->body, SpecScope::ExampleGroup);
        } else if (scope == SpecScope::ClassBody && isRSpecLocalContext(call, parser, ctx.state)) {
            auto *block = down_cast_nonnull<pm_block_node_t>(call->block);
            collectLetSignatureTargets(block->body, SpecScope::LocalContext);
        }
    }
}

bool CommentsAssociator::typeAliasAllowedInContext() const {
    return !contextAllowingTypeAlias.empty() && contextAllowingTypeAlias.back().first;
}

// Finds standalone RBS comments (not attached to any Ruby code) between lastLine and currentLine,
// and inserts synthetic placeholder nodes into the AST. 2 types of placeholders are created:
// 1. Bind comments (#: self as Type): placeholders later replaced with T.bind(self, Type)
// 2. Type alias comments (#: type foo = String): placeholders later replaced with T.type_alias { String }
// Returns the number of placeholder nodes inserted.
int CommentsAssociator::maybeInsertStandalonePlaceholders(pm_node_list_t &nodes, int index, int lastLine,
                                                          int currentLine) {
    if (lastLine == currentLine) {
        return 0;
    }

    auto inserted = 0;
    pm_node_t *continuationFor = nullptr;

    for (auto it = commentByLine.begin(); it != commentByLine.end();) {
        if (it->first <= lastLine) {
            it++;
            continue;
        }

        if (it->first >= currentLine) {
            break;
        }

        if (continuationFor && absl::StartsWith(it->second.string, MULTILINE_RBS_PREFIX)) {
            signaturesForNode[continuationFor].emplace_back(move(it->second));
            // Note: can't extend location on pm_node_t easily, skip for now
            it = commentByLine.erase(it);
            continue;
        }

        auto commentString = it->second.string;

        // Unlike bind comments, standalone absurd assertions have no valid runtime expression.
        // Trailing comments may be in range too (e.g., after an empty branch) and belong to their line's node.
        if (regex_search(commentString.begin(), commentString.end(), absurdCommentPattern) && isOnOwnLine(it->second)) {
            continuationFor = nullptr;

            if (auto e = ctx.beginIndexerError(it->second.loc, core::errors::Rewriter::RBSAssertionError)) {
                e.setHeader("RBS absurd must always be used with a raise");
            }

            it = commentByLine.erase(it);
            continue;
        }

        // Handle bind comments: `#: self as Type`
        // Creates a synthetic placeholder node that will be replaced with T.bind(self, Type)
        if (absl::StartsWith(it->second.string, BIND_PREFIX)) {
            continuationFor = nullptr;

            // Create placeholder node with special marker constant ID
            pm_node_t *placeholder = createSyntheticPlaceholder(it->second, RBS_SYNTHETIC_BIND_MARKER);

            // Register comment for later processing by AssertionsRewriter
            assertionsForNode[placeholder] = vector<CommentNode>{it->second};
            it = commentByLine.erase(it);

            // Insert placeholder into statement list
            insertNodeAtIndex(nodes, placeholder, index);
            inserted++;

            continue;
        }

        // Handle type alias comments: `#: type foo = String`
        // Creates a constant assignment: `type foo = T.type_alias { String }`
        // This allows using `foo` as a type alias later (e.g., `#: self as foo`)
        std::match_results<std::string_view::const_iterator> matches;
        if (std::regex_match(commentString.begin(), commentString.end(), matches, TYPE_ALIAS_PATTERN)) {
            // Type aliases are only allowed at top level or in class/module bodies
            if (!typeAliasAllowedInContext()) {
                if (auto e = ctx.beginError(it->second.loc, core::errors::Rewriter::RBSUnusedComment)) {
                    e.setHeader("Unexpected RBS type alias comment");
                    e.addErrorNote("RBS type aliases are only allowed at top level or in class and module bodies");
                    if (!contextAllowingTypeAlias.empty()) {
                        auto loc = contextAllowingTypeAlias.back().second;
                        e.addErrorLine(ctx.locAt(loc), "Enclosing context:");
                    }
                }

                it = commentByLine.erase(it);
                continue;
            }

            // Register the constant name (e.g., "type foo") in the symbol table
            auto nameStr = std::string(TYPE_ALIAS_PREFIX) + matches[1].str();
            ctx.state.enterNameConstant(nameStr);

            // Create placeholder for the type expression
            // This will be replaced with T.type_alias { Type } by SigsRewriter
            pm_node_t *placeholder = createSyntheticPlaceholder(it->second, RBS_SYNTHETIC_TYPE_ALIAS_MARKER);

            // Register comment for later processing by SigsRewriter
            signaturesForNode[placeholder] = vector<CommentNode>{it->second};

            continuationFor = placeholder;

            // Create constant assignment node: `type foo = placeholder`
            pm_constant_id_t name_id = prism.addConstantToPool(nameStr);
            pm_node_t *constantWrite = prism.ConstantWriteNode(it->second.loc, name_id, placeholder);

            // Insert the assignment into the statement list
            insertNodeAtIndex(nodes, constantWrite, index);
            inserted++;
            it = commentByLine.erase(it);
            continue;
        }

        continuationFor = nullptr;

        it++;
    }

    return inserted;
}

// Walks a conditional node and associates RBS comments.
// Handles if/unless/elsif/else conditionals (both block and modifier forms) and ternary operators.
void CommentsAssociator::walkConditionalNode(pm_node_t *node, pm_node_t *predicate, pm_statements_node_t *&statements,
                                             pm_node_t *&elsePart, std::string_view kind) {
    auto nodeLoc = translateLocation(node->location);
    auto beginLine = posToLine(nodeLoc.beginPos());
    auto endLine = posToLine(nodeLoc.endPos());

    if (beginLine == endLine) {
        associateAssertionCommentsToNode(node);
    }

    walkNode(predicate);

    lastLine = posToLine(nodeLoc.beginPos());

    pm_node_t *thenBody = up_cast(statements);
    // Bound to thenBody so processTrailingComments doesn't scan into the else branch.
    pm_node_t *thenBound = thenBody ? thenBody : node;
    pm_node_t *thenResult = walkBody(thenBound, thenBody);
    statements = down_cast_nonnull<pm_statements_node_t>(thenResult);

    if (thenResult) {
        auto thenLoc = translateLocation(thenResult->location);
        lastLine = posToLine(thenLoc.endPos());
    }

    elsePart = walkBody(node, elsePart);

    if (beginLine != endLine) {
        associateAssertionCommentsToNode(node);
    }

    consumeCommentsInsideNode(node, kind);
}

void CommentsAssociator::processTrailingComments(pm_node_t *node, pm_node_list_t &nodes) {
    if (node == nullptr || contextAllowingTypeAlias.empty()) {
        return;
    }

    // The program node location only spans until the last statement end (or (0, 0) for comment-only files)
    // In order to find all top level RBS type alias comments, we need to scan every line of the program.
    int endLine = isa_node<pm_program_node_t>(node) ? INT32_MAX : posToLine(translateLocation(node->location).endPos());

    maybeInsertStandalonePlaceholders(nodes, nodes.size, lastLine, endLine);
    lastLine = endLine;
}

pm_node_t *CommentsAssociator::walkBody(pm_node_t *node, pm_node_t *body) {
    // Empty class/module bodies can still contain RBS type alias comments.
    // Check for standalone placeholders before falling through to the general null-body path.
    if (typeAliasAllowedInContext() && body == nullptr) {
        auto loc = translateLocation(node->location);
        int endLine = core::Loc::pos2Detail(ctx.file.data(ctx), loc.endPos()).line;
        pm_node_list_t nodes = prism.emptyNodeList();

        maybeInsertStandalonePlaceholders(nodes, 0, lastLine, endLine);
        lastLine = endLine;

        if (nodes.size > 0) {
            return prism.StatementsNode(loc, absl::MakeSpan(nodes.nodes, nodes.size));
        }
        return nullptr;
    }

    if (body == nullptr) {
        pm_node_list_t nodes = prism.emptyNodeList();
        processTrailingComments(node, nodes);

        if (nodes.size > 0) {
            auto loc = translateLocation(node->location);
            return prism.StatementsNode(loc, absl::MakeSpan(nodes.nodes, nodes.size));
        }
        return nullptr;
    }

    if (auto *begin = down_cast<pm_begin_node_t>(body)) {
        // The body is already a Begin node, so we don't need any wrapping
        walkNode(body);

        if (begin->statements) {
            processTrailingComments(node, begin->statements->body);
        }

        return body;
    }

    if (auto *statements = down_cast<pm_statements_node_t>(body)) {
        walkNode(body);
        processTrailingComments(node, statements->body);

        return body;
    }

    // The body is a single node, we'll need to wrap it if we find standalone RBS comments
    pm_node_list_t beforeNodesData = prism.emptyNodeList();
    PrismNodeListPtr beforeNodes(&beforeNodesData, prismNodeListFree);

    // Visit standalone RBS comments before the body node
    auto bodyLoc = translateLocation(body->location);
    auto currentLine = posToLine(bodyLoc.beginPos());
    maybeInsertStandalonePlaceholders(*beforeNodes, 0, lastLine, currentLine);
    lastLine = currentLine;

    walkNode(body);

    // Visit standalone RBS comments after the body node
    pm_node_list_t afterNodesData = prism.emptyNodeList();
    PrismNodeListPtr afterNodes(&afterNodesData, prismNodeListFree);
    processTrailingComments(node, *afterNodes);

    if (beforeNodes->size > 0 || afterNodes->size > 0) {
        pm_node_list_t nodes = prism.nodeListWithCapacity(beforeNodes->size + 1 + afterNodes->size);

        // Add before nodes
        for (size_t i = 0; i < beforeNodes->size; i++) {
            pm_node_list_append(&nodes, beforeNodes->nodes[i]);
        }

        // Add the body node
        pm_node_list_append(&nodes, body);

        // Add after nodes
        for (size_t i = 0; i < afterNodes->size; i++) {
            pm_node_list_append(&nodes, afterNodes->nodes[i]);
        }

        // Create a StatementsNode with all the combined nodes
        auto bodyLoc = translateLocation(body->location);
        pm_node_t *statements = prism.StatementsNode(bodyLoc, absl::MakeSpan(nodes.nodes, nodes.size));

        return statements;
    }

    return body;
}

template <typename PrismNode> void CommentsAssociator::walkAssignmentNode(pm_node_t *untypedNode) {
    auto *assign = down_cast_nonnull<PrismNode>(untypedNode);
    associateAssertionCommentsToNode(assign->value, true);
    walkNode(assign->value);
    consumeCommentsInsideNode(untypedNode, "assign");
}

template <typename PrismNode>
void CommentsAssociator::walkCallAssignmentNode(pm_node_t *untypedNode, std::string_view label) {
    auto *assign = down_cast_nonnull<PrismNode>(untypedNode);
    associateAssertionCommentsToNode(assign->value, true);
    walkNode(assign->value);
    walkNode(assign->receiver);
    consumeCommentsInsideNode(untypedNode, label);
}

template <typename PrismNode>
void CommentsAssociator::walkIndexAssignmentNode(pm_node_t *untypedNode, std::string_view label) {
    auto *assign = down_cast_nonnull<PrismNode>(untypedNode);
    associateAssertionCommentsToNode(assign->value, true);
    walkNode(assign->receiver);
    if (assign->arguments != nullptr) {
        walkNodes(assign->arguments->arguments);
    }
    walkNode(up_cast(assign->block));
    walkNode(assign->value);
    consumeCommentsInsideNode(untypedNode, label);
}

void CommentsAssociator::walkNodes(pm_node_list_t &nodes) {
    for (size_t i = 0; i < nodes.size; i++) {
        auto node = nodes.nodes[i];
        walkNode(node);
    }
}

void CommentsAssociator::walkArgumentsNode(pm_arguments_node_t *args) {
    if (args) {
        walkNodes(args->arguments);
    }
}

void CommentsAssociator::walkStatements(pm_node_list_t &nodes) {
    for (size_t i = 0; i < nodes.size; i++) {
        auto *stmt = nodes.nodes[i];

        if (isa_node<pm_ensure_node_t>(stmt)) {
            // Ensure need to be visited handled differently because of how we desugar their structure.
            // The bind needs to be added _inside_ them and not before if we want the type to be applied
            // properly.
            walkNode(stmt);
            continue;
        }

        auto stmtLoc = translateLocation(stmt->location);
        auto beginLine = posToLine(stmtLoc.beginPos());

        auto inserted = maybeInsertStandalonePlaceholders(nodes, i, lastLine, beginLine);
        i += inserted;

        auto prevLastLine = lastLine;
        walkNode(stmt);
        consumeOrphanedSignatureComments(prevLastLine, beginLine);

        lastLine = posToLine(stmtLoc.endPos());
    }
}

void CommentsAssociator::walkNode(pm_node_t *node) {
    if (node == nullptr) {
        return;
    }

    // If all RBS comments have been processed and associated with nodes, we can skip walking the rest of the tree.
    if (commentByLine.empty()) {
        return;
    }

    switch (PM_NODE_TYPE(node)) {
        case PM_AND_NODE: {
            auto *and_ = down_cast_nonnull<pm_and_node_t>(node);
            associateAssertionCommentsToNode(node);
            walkNode(and_->right);
            walkNode(and_->left);
            consumeCommentsInsideNode(node, "and");
            break;
        }
        case PM_ARRAY_NODE: {
            auto *array = down_cast_nonnull<pm_array_node_t>(node);
            associateAssertionCommentsToNode(node);
            walkNodes(array->elements);
            consumeCommentsInsideNode(node, "array");
            break;
        }
        case PM_INTERPOLATED_STRING_NODE: {
            auto *string = down_cast_nonnull<pm_interpolated_string_node_t>(node);
            associateAssertionCommentsToNode(node);
            walkNodes(string->parts);
            consumeCommentsInsideNode(node, "string");
            break;
        }
        case PM_INTERPOLATED_SYMBOL_NODE: {
            auto *symbol = down_cast_nonnull<pm_interpolated_symbol_node_t>(node);
            associateAssertionCommentsToNode(node);
            walkNodes(symbol->parts);
            consumeCommentsInsideNode(node, "symbol");
            break;
        }
        case PM_INTERPOLATED_REGULAR_EXPRESSION_NODE: {
            auto *regexp = down_cast_nonnull<pm_interpolated_regular_expression_node_t>(node);
            associateAssertionCommentsToNode(node);
            walkNodes(regexp->parts);
            consumeCommentsInsideNode(node, "regexp");
            break;
        }
        case PM_INTERPOLATED_X_STRING_NODE: {
            auto *string = down_cast_nonnull<pm_interpolated_x_string_node_t>(node);
            associateAssertionCommentsToNode(node);
            walkNodes(string->parts);
            consumeCommentsInsideNode(node, "xstring");
            break;
        }
        case PM_BEGIN_NODE: {
            auto *begin = down_cast_nonnull<pm_begin_node_t>(node);

            // PM_BEGIN_NODE represents both implicit begins (parenthesized expressions) and explicit begins
            // (begin...end blocks)
            bool isExplicitBegin = begin->begin_keyword_loc.start != begin->begin_keyword_loc.end;

            if (isExplicitBegin) {
                // Explicit begin...end block
                associateAssertionCommentsToNode(node);
            } else {
                // Implicit begin node (wrapping expressions)
                if (begin->statements && begin->statements->body.size > 0) {
                    auto firstStmtLoc = translateLocation(begin->statements->body.nodes[0]->location);
                    auto nodeLoc = translateLocation(node->location);
                    // Only associate assertion comments if it tightly wraps a single expression:
                    // e.g. (x &&= "foo") #:Integer
                    if (firstStmtLoc.endPos() + 1 == nodeLoc.endPos()) {
                        associateAssertionCommentsToNode(node);
                    }
                }
            }

            if (begin->statements) {
                walkStatements(begin->statements->body);
            }

            walkNode(up_cast(begin->rescue_clause));
            walkNode(up_cast(begin->else_clause));
            walkNode(up_cast(begin->ensure_clause));

            auto nodeLoc = translateLocation(node->location);
            lastLine = posToLine(nodeLoc.endPos());
            consumeCommentsInsideNode(node, "begin");
            break;
        }
        case PM_EMBEDDED_STATEMENTS_NODE: {
            auto *embedded = down_cast_nonnull<pm_embedded_statements_node_t>(node);
            walkNode(up_cast(embedded->statements));
            consumeCommentsInsideNode(node, "interpolation");
            break;
        }
        case PM_BLOCK_NODE: {
            auto *block = down_cast_nonnull<pm_block_node_t>(node);

            auto blockLoc = translateLocation(node->location);
            auto beginLine = posToLine(blockLoc.beginPos());
            consumeCommentsUntilLine(beginLine);

            associateAssertionCommentsToNode(node);

            block->body = walkBody(node, block->body);
            auto endLine = posToLine(blockLoc.endPos());
            consumeCommentsBetweenLines(beginLine, endLine, "block");
            break;
        }
        case PM_LAMBDA_NODE: {
            auto *lambda = down_cast_nonnull<pm_lambda_node_t>(node);
            auto lambdaLoc = translateLocation(node->location);
            auto beginLine = posToLine(lambdaLoc.beginPos());
            associateAssertionCommentsToNode(node);

            lambda->body = walkBody(node, lambda->body);
            auto endLine = posToLine(lambdaLoc.endPos());
            consumeCommentsBetweenLines(beginLine, endLine, "lambda");
            break;
        }
        case PM_BREAK_NODE: {
            auto *break_ = down_cast_nonnull<pm_break_node_t>(node);

            // Only associate comments if the last expression is on the same line as the break
            if (auto *args = break_->arguments; args && args->arguments.size > 0) {
                auto breakLoc = translateLocation(node->location);
                auto breakLine = posToLine(breakLoc.beginPos());
                auto lastArgIdx = args->arguments.size - 1;
                auto lastArgLoc = translateLocation(args->arguments.nodes[lastArgIdx]->location);
                auto lastExprLine = posToLine(lastArgLoc.beginPos());
                if (lastExprLine == breakLine) {
                    associateAssertionCommentsToNode(node);
                }

                walkNodes(args->arguments);
            }

            consumeCommentsInsideNode(node, "break");
            break;
        }
        case PM_CASE_NODE: {
            auto *case_ = down_cast_nonnull<pm_case_node_t>(node);

            associateAssertionCommentsToNode(node);
            walkNode(case_->predicate);
            walkNodes(case_->conditions);
            case_->else_clause = down_cast_nonnull<pm_else_node_t>(walkBody(node, up_cast(case_->else_clause)));
            consumeCommentsInsideNode(node, "case");
            break;
        }
        case PM_CASE_MATCH_NODE: {
            auto *case_ = down_cast_nonnull<pm_case_match_node_t>(node);

            associateAssertionCommentsToNode(node);
            walkNode(case_->predicate);
            walkNodes(case_->conditions);
            case_->else_clause = down_cast_nonnull<pm_else_node_t>(walkBody(node, up_cast(case_->else_clause)));
            consumeCommentsInsideNode(node, "case");
            break;
        }
        case PM_CLASS_NODE: {
            auto *cls = down_cast_nonnull<pm_class_node_t>(node);

            auto classKeywordLoc = translateLocation(cls->class_keyword_loc);
            contextAllowingTypeAlias.push_back(make_pair(true, classKeywordLoc));
            associateSignatureCommentsToNode(node);

            auto classLoc = translateLocation(node->location);
            auto beginLine = posToLine(classLoc.beginPos());
            consumeCommentsUntilLine(beginLine);

            collectLetSignatureTargets(cls->body, SpecScope::ClassBody);
            cls->body = walkBody(up_cast(cls), cls->body);

            auto endLine = posToLine(classLoc.endPos());
            consumeCommentsBetweenLines(beginLine, endLine, "class");
            contextAllowingTypeAlias.pop_back();
            break;
        }
        case PM_CALL_NODE: {
            auto *call = down_cast_nonnull<pm_call_node_t>(node);

            if (isMethodDefSignatureTarget(node, parser, ctx.state)) {
                // This call wraps a method definition, like `private def foo; end` or `module_function def foo; end`.
                associateSignatureCommentsToNode(node);
                associateAssertionCommentsToNode(node);
                walkNode(call->receiver);
                walkArgumentsNode(call->arguments);
                consumeCommentsInsideNode(node, "call");
            } else if (parser.isAttrAccessorCall(node)) {
                associateSignatureCommentsToNode(node);
                associateAssertionCommentsToNode(node);
                walkNode(call->receiver);
                walkArgumentsNode(call->arguments);
                consumeCommentsInsideNode(node, "call");
            } else if (call->arguments != nullptr && call->arguments->arguments.size == 1 &&
                       parser.isSafeNavigationCall(node) && parser.isSetterCall(node)) {
                // Handle safe navigation setter calls: `foo&.bar = val #: Type`
                associateAssertionCommentsToNode(call->arguments->arguments.nodes[0]);
                walkNode(call->arguments->arguments.nodes[0]);
                consumeCommentsInsideNode(node, "safe navigation call");
            } else if (parser.resolveConstant(call->name) == "[]=" || parser.isSetterCall(node)) {
                // This is an assign through a call, either: `foo[key]=(y)` or `foo.x=(y)`
                //
                // Note: the parser groups the args on the right hand side of the assignment into an array node:
                //  * for `foo.x = 1, 2` the args are `[1, 2]`
                //  * for `foo[k1, k2] = 1, 2` the args are `[k1, k2, [1, 2]]`
                //
                // We always apply the cast starting from the last arg by walking them in reverse order.
                if (auto *args = call->arguments) {
                    for (int i = args->arguments.size - 1; i >= 0; i--) {
                        walkNode(args->arguments.nodes[i]);
                    }
                }
                walkNode(call->receiver);
                consumeCommentsInsideNode(node, "call");
            } else {
                if (letSignatureTargets.contains(node)) {
                    // This call becomes a method definition, like `let(:foo) { ... }` inside a `describe` block.
                    associateSignatureCommentsToNode(node);
                }
                associateAssertionCommentsToNode(node);
                walkNode(call->receiver);
                walkArgumentsNode(call->arguments);
                walkNode(call->block);
            }
            break;
        }
        case PM_CALL_AND_WRITE_NODE: {
            walkCallAssignmentNode<pm_call_and_write_node_t>(node, "and_asgn");
            break;
        }
        case PM_CALL_OR_WRITE_NODE: {
            walkCallAssignmentNode<pm_call_or_write_node_t>(node, "or_asgn");
            break;
        }
        case PM_CALL_OPERATOR_WRITE_NODE: {
            walkCallAssignmentNode<pm_call_operator_write_node_t>(node, "op_asgn");
            break;
        }
        case PM_INDEX_AND_WRITE_NODE: {
            walkIndexAssignmentNode<pm_index_and_write_node_t>(node, "and_asgn");
            break;
        }
        case PM_INDEX_OR_WRITE_NODE: {
            walkIndexAssignmentNode<pm_index_or_write_node_t>(node, "or_asgn");
            break;
        }
        case PM_INDEX_OPERATOR_WRITE_NODE: {
            walkIndexAssignmentNode<pm_index_operator_write_node_t>(node, "op_asgn");
            break;
        }
        case PM_DEF_NODE: {
            auto *def = down_cast_nonnull<pm_def_node_t>(node);

            auto defKeywordLoc = translateLocation(def->def_keyword_loc);
            contextAllowingTypeAlias.push_back(make_pair(false, defKeywordLoc));
            associateSignatureCommentsToNode(node);

            // This is a singleton method definition (def obj.method) if receiver exists
            walkNode(def->receiver);
            def->body = walkBody(up_cast(def), def->body);

            consumeCommentsInsideNode(node, "method");
            contextAllowingTypeAlias.pop_back();
            break;
        }
        case PM_ELSE_NODE: {
            auto *else_ = down_cast_nonnull<pm_else_node_t>(node);
            walkNode(up_cast(else_->statements));
            // Leave comments on the `end` line for the parent node to associate.
            auto beginLine = posToLine(translateLocation(node->location).beginPos());
            int endLine;
            if (else_->statements) {
                endLine = posToLine(translateLocation(up_cast(else_->statements)->location).endPos());
            } else {
                endLine = beginLine;
            }
            consumeCommentsBetweenLines(beginLine, endLine, "else");
            break;
        }
        case PM_ENSURE_NODE: {
            auto *ensure = down_cast_nonnull<pm_ensure_node_t>(node);
            walkNode(up_cast(ensure->statements));
            consumeCommentsInsideNode(node, "ensure");
            break;
        }
        case PM_FOR_NODE: {
            auto *for_ = down_cast_nonnull<pm_for_node_t>(node);

            associateAssertionCommentsToNode(node);
            walkNode(for_->collection);
            walkNode(for_->index);
            walkNode(up_cast(for_->statements));
            consumeCommentsInsideNode(node, "for");
            break;
        }
        case PM_HASH_NODE: {
            auto *hash = down_cast_nonnull<pm_hash_node_t>(node);
            associateAssertionCommentsToNode(node);
            walkNodes(hash->elements);
            consumeCommentsInsideNode(node, "hash");
            break;
        }
        case PM_IF_NODE: {
            auto *if_ = down_cast_nonnull<pm_if_node_t>(node);
            walkConditionalNode(node, if_->predicate, if_->statements, if_->subsequent, "if");
            break;
        }
        case PM_UNLESS_NODE: {
            auto *unless_ = down_cast_nonnull<pm_unless_node_t>(node);

            pm_node_t *elseClause = up_cast(unless_->else_clause);
            walkConditionalNode(node, unless_->predicate, unless_->statements, elseClause, "unless");
            unless_->else_clause = down_cast_nonnull<pm_else_node_t>(elseClause);
            break;
        }
        case PM_IN_NODE: {
            auto *inPattern = down_cast_nonnull<pm_in_node_t>(node);
            walkNode(inPattern->pattern);
            // Note: InNode doesn't have a guard field in Prism
            walkNode(up_cast(inPattern->statements));
            consumeCommentsInsideNode(node, "in_pattern");
            break;
        }
        case PM_KEYWORD_HASH_NODE: {
            auto *kwh = down_cast_nonnull<pm_keyword_hash_node_t>(node);
            walkNodes(kwh->elements);
            consumeCommentsInsideNode(node, "keyword arguments");
            break;
        }
        case PM_MULTI_WRITE_NODE: {
            auto *masgn = down_cast_nonnull<pm_multi_write_node_t>(node);
            associateAssertionCommentsToNode(masgn->value, true);
            walkNode(masgn->value);
            consumeCommentsInsideNode(node, "masgn");
            break;
        }
        case PM_MODULE_NODE: {
            auto *mod = down_cast_nonnull<pm_module_node_t>(node);

            auto moduleKeywordLoc = translateLocation(mod->module_keyword_loc);
            contextAllowingTypeAlias.push_back(make_pair(true, moduleKeywordLoc));
            associateSignatureCommentsToNode(node);

            auto modLoc = translateLocation(node->location);
            auto beginLine = posToLine(modLoc.beginPos());
            consumeCommentsUntilLine(beginLine);

            collectLetSignatureTargets(mod->body, SpecScope::ClassBody);
            mod->body = walkBody(up_cast(mod), mod->body);

            auto endLine = posToLine(modLoc.endPos());
            consumeCommentsBetweenLines(beginLine, endLine, "module");
            contextAllowingTypeAlias.pop_back();
            break;
        }
        case PM_NEXT_NODE: {
            auto *next = down_cast_nonnull<pm_next_node_t>(node);

            // Only associate comments if the last expression is on the same line as the next
            if (auto *args = next->arguments; args && args->arguments.size > 0) {
                auto nextLoc = translateLocation(node->location);
                auto nextLine = posToLine(nextLoc.beginPos());
                auto lastArgIdx = args->arguments.size - 1;
                auto lastArgLoc = translateLocation(args->arguments.nodes[lastArgIdx]->location);
                auto lastExprLine = posToLine(lastArgLoc.beginPos());
                if (lastExprLine == nextLine) {
                    associateAssertionCommentsToNode(node);
                }
                walkNodes(args->arguments);
            }
            consumeCommentsInsideNode(node, "next");
            break;
        }
        case PM_OR_NODE: {
            auto *or_ = down_cast_nonnull<pm_or_node_t>(node);
            associateAssertionCommentsToNode(node);
            walkNode(or_->right);
            walkNode(or_->left);
            consumeCommentsInsideNode(node, "or");
            break;
        }
        case PM_ASSOC_NODE: {
            auto *pair = down_cast_nonnull<pm_assoc_node_t>(node);
            walkNode(pair->value);
            walkNode(pair->key);
            consumeCommentsInsideNode(node, "pair");
            break;
        }
        case PM_RESCUE_NODE: {
            auto *rescue = down_cast_nonnull<pm_rescue_node_t>(node);

            auto rescueLoc = translateLocation(node->location);
            auto beginLine = posToLine(rescueLoc.beginPos());
            auto endLine = posToLine(rescueLoc.endPos());

            if (beginLine == endLine) {
                // Single line rescue that may have an assertion comment
                // Walk statements in the rescue body
                if (rescue->statements) {
                    walkNode(up_cast(rescue->statements));
                }
                // Walk subsequent rescue clauses
                if (rescue->subsequent) {
                    walkNode(up_cast(rescue->subsequent));
                }
            } else {
                // Multi-line rescue
                // Walk subsequent rescue clauses first for multi-line
                if (rescue->subsequent) {
                    walkNode(up_cast(rescue->subsequent));
                }
                // Walk statements in the rescue body
                if (rescue->statements) {
                    walkNode(up_cast(rescue->statements));
                }
            }

            consumeCommentsBetweenLines(beginLine, endLine, "rescue");
            break;
        }
        case PM_RESCUE_MODIFIER_NODE: {
            auto *rescueMod = down_cast_nonnull<pm_rescue_modifier_node_t>(node);
            walkNode(rescueMod->rescue_expression);
            walkNode(rescueMod->expression);
            consumeCommentsInsideNode(node, "rescue");
            break;
        }
        case PM_RETURN_NODE: {
            auto *ret = down_cast_nonnull<pm_return_node_t>(node);

            // Only associate comments if the last expression is on the same line as the return
            if (auto *args = ret->arguments; args && args->arguments.size > 0) {
                auto returnLoc = translateLocation(node->location);
                auto returnLine = posToLine(returnLoc.beginPos());
                auto lastArgIdx = args->arguments.size - 1;
                auto lastArgLoc = translateLocation(args->arguments.nodes[lastArgIdx]->location);
                auto lastExprLine = posToLine(lastArgLoc.beginPos());
                if (lastExprLine == returnLine) {
                    associateAssertionCommentsToNode(node);
                }
                walkNodes(args->arguments);
            }
            consumeCommentsInsideNode(node, "return");
            break;
        }
        case PM_SINGLETON_CLASS_NODE: {
            auto *sclass = down_cast_nonnull<pm_singleton_class_node_t>(node);

            auto classKeywordLoc = translateLocation(sclass->class_keyword_loc);
            contextAllowingTypeAlias.push_back(make_pair(true, classKeywordLoc));
            associateSignatureCommentsToNode(node);

            auto sclassLoc = translateLocation(node->location);
            auto beginLine = posToLine(sclassLoc.beginPos());
            consumeCommentsUntilLine(beginLine);

            collectLetSignatureTargets(sclass->body, SpecScope::ClassBody);
            sclass->body = walkBody(up_cast(sclass), sclass->body);

            auto endLine = posToLine(sclassLoc.endPos());
            consumeCommentsBetweenLines(beginLine, endLine, "sclass");
            contextAllowingTypeAlias.pop_back();
            break;
        }
        case PM_SPLAT_NODE: {
            auto *splat = down_cast_nonnull<pm_splat_node_t>(node);
            walkNode(splat->expression);
            consumeCommentsInsideNode(node, "splat");
            break;
        }
        case PM_ASSOC_SPLAT_NODE: {
            auto *splatAssoc = down_cast_nonnull<pm_assoc_splat_node_t>(node);
            if (auto *value = splatAssoc->value) {
                associateAssertionCommentsToNode(value);
                walkNode(value);
            }
            break;
        }
        case PM_FORWARDING_SUPER_NODE: {
            auto *super_ = down_cast_nonnull<pm_forwarding_super_node_t>(node);
            associateAssertionCommentsToNode(node);
            walkNode(up_cast(super_->block));
            consumeCommentsInsideNode(node, "super");
            break;
        }
        case PM_SUPER_NODE: {
            auto *super_ = down_cast_nonnull<pm_super_node_t>(node);
            associateAssertionCommentsToNode(node);
            walkArgumentsNode(super_->arguments);
            walkNode(super_->block);
            consumeCommentsInsideNode(node, "super");
            break;
        }
        case PM_UNTIL_NODE: {
            auto *until = down_cast_nonnull<pm_until_node_t>(node);

            // Check if this is post-condition until (modifier form: "body until condition")
            bool isModifier = PM_NODE_FLAG_P(until, PM_LOOP_FLAGS_BEGIN_MODIFIER);

            if (isModifier) {
                // Post until: body executes first, then condition is checked
                walkNode(until->predicate);
                walkNode(up_cast(until->statements));
            } else {
                // Regular until: condition is checked first, then body
                associateAssertionCommentsToNode(node);
                walkNode(until->predicate);
                walkNode(up_cast(until->statements));
            }
            consumeCommentsInsideNode(node, "until");
            break;
        }
        case PM_WHEN_NODE: {
            auto *when = down_cast_nonnull<pm_when_node_t>(node);
            walkNode(up_cast(when->statements));
            if (when->statements) {
                consumeCommentsInsideNode(up_cast(when->statements), "when");
            }
            break;
        }
        case PM_WHILE_NODE: {
            auto *while_ = down_cast_nonnull<pm_while_node_t>(node);

            // Check if this is post-condition while (modifier form: "body while condition")
            bool isModifier = PM_NODE_FLAG_P(while_, PM_LOOP_FLAGS_BEGIN_MODIFIER);

            if (isModifier) {
                // Post while: body executes first, then condition is checked
                walkNode(while_->predicate);
                walkNode(up_cast(while_->statements));
            } else {
                // Regular while: condition is checked first, then body
                associateAssertionCommentsToNode(node);
                walkNode(while_->predicate);
                walkNode(up_cast(while_->statements));
            }
            consumeCommentsInsideNode(node, "while");
            break;
        }
        case PM_PROGRAM_NODE: {
            auto *program = down_cast_nonnull<pm_program_node_t>(node);

            // A program may contain top level RBS type alias comments
            auto programLoc = translateLocation(node->location);
            contextAllowingTypeAlias.emplace_back(true, programLoc);

            collectLetSignatureTargets(up_cast(program->statements), SpecScope::ClassBody);
            program->statements = down_cast_nonnull<pm_statements_node_t>(walkBody(node, up_cast(program->statements)));

            contextAllowingTypeAlias.pop_back();
            break;
        }
        case PM_STATEMENTS_NODE: {
            auto *statements = down_cast_nonnull<pm_statements_node_t>(node);
            walkStatements(statements->body);
            break;
        }
        case PM_PARENTHESES_NODE: {
            auto *paren = down_cast_nonnull<pm_parentheses_node_t>(node);
            associateAssertionCommentsToNode(node);
            walkNode(paren->body);
            consumeCommentsInsideNode(node, "begin");
            break;
        }
        case PM_LOCAL_VARIABLE_OPERATOR_WRITE_NODE: {
            walkAssignmentNode<pm_local_variable_operator_write_node_t>(node);
            break;
        }
        case PM_LOCAL_VARIABLE_AND_WRITE_NODE: {
            walkAssignmentNode<pm_local_variable_and_write_node_t>(node);
            break;
        }
        case PM_LOCAL_VARIABLE_OR_WRITE_NODE: {
            walkAssignmentNode<pm_local_variable_or_write_node_t>(node);
            break;
        }
        case PM_CONSTANT_OPERATOR_WRITE_NODE: {
            walkAssignmentNode<pm_constant_operator_write_node_t>(node);
            break;
        }
        case PM_CONSTANT_AND_WRITE_NODE: {
            walkAssignmentNode<pm_constant_and_write_node_t>(node);
            break;
        }
        case PM_CONSTANT_OR_WRITE_NODE: {
            walkAssignmentNode<pm_constant_or_write_node_t>(node);
            break;
        }
        case PM_INSTANCE_VARIABLE_OPERATOR_WRITE_NODE: {
            walkAssignmentNode<pm_instance_variable_operator_write_node_t>(node);
            break;
        }
        case PM_INSTANCE_VARIABLE_AND_WRITE_NODE: {
            walkAssignmentNode<pm_instance_variable_and_write_node_t>(node);
            break;
        }
        case PM_INSTANCE_VARIABLE_OR_WRITE_NODE: {
            walkAssignmentNode<pm_instance_variable_or_write_node_t>(node);
            break;
        }
        case PM_CLASS_VARIABLE_OPERATOR_WRITE_NODE: {
            walkAssignmentNode<pm_class_variable_operator_write_node_t>(node);
            break;
        }
        case PM_CLASS_VARIABLE_AND_WRITE_NODE: {
            walkAssignmentNode<pm_class_variable_and_write_node_t>(node);
            break;
        }
        case PM_CLASS_VARIABLE_OR_WRITE_NODE: {
            walkAssignmentNode<pm_class_variable_or_write_node_t>(node);
            break;
        }
        case PM_GLOBAL_VARIABLE_OPERATOR_WRITE_NODE: {
            walkAssignmentNode<pm_global_variable_operator_write_node_t>(node);
            break;
        }
        case PM_GLOBAL_VARIABLE_AND_WRITE_NODE: {
            walkAssignmentNode<pm_global_variable_and_write_node_t>(node);
            break;
        }
        case PM_GLOBAL_VARIABLE_OR_WRITE_NODE: {
            walkAssignmentNode<pm_global_variable_or_write_node_t>(node);
            break;
        }
        case PM_LOCAL_VARIABLE_WRITE_NODE: {
            walkAssignmentNode<pm_local_variable_write_node_t>(node);
            break;
        }
        case PM_CONSTANT_WRITE_NODE: {
            walkAssignmentNode<pm_constant_write_node_t>(node);
            break;
        }
        case PM_INSTANCE_VARIABLE_WRITE_NODE: {
            walkAssignmentNode<pm_instance_variable_write_node_t>(node);
            break;
        }
        case PM_CLASS_VARIABLE_WRITE_NODE: {
            walkAssignmentNode<pm_class_variable_write_node_t>(node);
            break;
        }
        case PM_GLOBAL_VARIABLE_WRITE_NODE: {
            walkAssignmentNode<pm_global_variable_write_node_t>(node);
            break;
        }
        default: {
            associateAssertionCommentsToNode(node);
            consumeCommentsInsideNode(node, "other");
            break;
        }
    }
}

CommentMap CommentsAssociator::run(pm_node_t *node) {
    // Remove any comments that don't start with RBS prefixes
    for (auto it = commentByLine.begin(); it != commentByLine.end();) {
        if (!absl::StartsWith(it->second.string, RBS_PREFIX) &&
            !absl::StartsWith(it->second.string, ANNOTATION_PREFIX) &&
            !absl::StartsWith(it->second.string, MULTILINE_RBS_PREFIX)) {
            it = commentByLine.erase(it);
        } else {
            ++it;
        }
    }

    lastLine = 0;
    walkNode(node);

    // Check for any remaining comments
    for (const auto &[line, comment] : commentByLine) {
        if (absl::StartsWith(comment.string, RBS_PREFIX) || absl::StartsWith(comment.string, MULTILINE_RBS_PREFIX)) {
            if (auto e = ctx.beginError(comment.loc, core::errors::Rewriter::RBSUnusedComment)) {
                e.setHeader("Unused RBS comment. Couldn't associate it with a method definition or a type assertion");
            }
        }
    }

    return CommentMap{signaturesForNode, assertionsForNode};
}

pm_node_t *CommentsAssociator::createSyntheticPlaceholder(const CommentNode &comment, pm_constant_id_t marker) {
    return prism.ConstantReadNode(marker, comment.loc);
}

CommentsAssociator::CommentsAssociator(core::MutableContext ctx, parser::Prism::Parser &parser,
                                       vector<core::LocOffsets> commentLocations)
    : ctx(ctx), parser(parser), prism(parser), commentLocations(commentLocations), commentByLine() {
    auto source = ctx.file.data(ctx).source();
    for (auto &loc : commentLocations) {
        auto commentString = source.substr(loc.beginPos(), loc.endPos() - loc.beginPos());
        auto start32 = static_cast<uint32_t>(loc.beginPos());
        auto end32 = static_cast<uint32_t>(loc.endPos());
        auto comment = CommentNode{core::LocOffsets{start32, end32}, commentString};

        auto line = posToLine(start32);
        commentByLine[line] = comment;
    }
}

} // namespace sorbet::rbs
