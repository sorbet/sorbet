#include "parser/prism/Parser.h"
#include "absl/types/span.h"
#include "core/errors/parser.h"
#include "parser/prism/Helpers.h"

using namespace std;

namespace sorbet::parser::Prism {

using namespace std::literals::string_view_literals;

Prism::ParseResult Parser::run(core::MutableContext ctx, bool preserveConcreteSyntax) {
    auto parser = make_unique<Prism::Parser>(ctx.file.data(ctx).source());
    pm_node_t *root = pm_parse(parser->getRawParserPointer());

    bool collectComments = ctx.state.cacheSensitiveOptions.rbsEnabled;
    vector<core::LocOffsets> comments;
    if (collectComments) {
        comments = parser->collectCommentLocations();
    }

    auto errors = parser->collectErrors();
    for (auto &error : errors) {
        if (error.id != PM_ERR_UNEXPECTED_TOKEN_CLOSE_CONTEXT) {
            auto loc = core::Loc(ctx.file, parser->translateLocation(error.location));
            if (auto e = ctx.state.beginIndexerError(loc, core::errors::Parser::ParserError)) {
                e.setHeader("{}", error.message);
            }
        }
    }

    return ParseResult{move(parser), root, move(comments)};
}

pm_parser_t *Parser::getRawParserPointer() {
    return parser;
}

core::LocOffsets Parser::translateLocation(pm_location_t location) const {
    return core::LocOffsets{location.start, location.start + location.length};
}

core::LocOffsets Parser::translateLocation(const uint8_t *start, const uint8_t *end) const {
    auto sourceStart = pm_parser_start(parser);
    uint32_t startPos = static_cast<uint32_t>(start - sourceStart);
    uint32_t endPos = static_cast<uint32_t>(end - sourceStart);

    return core::LocOffsets{startPos, endPos};
}

string_view Parser::source() const {
    auto start = pm_parser_start(parser);
    return cast_prism_string(start, pm_parser_end(parser) - start);
}

string_view Parser::resolveConstant(pm_constant_id_t constantId) const {
    ENFORCE(constantId != PM_CONSTANT_ID_UNSET,
            "resolveConstant called with PM_CONSTANT_ID_UNSET (anonymous parameter name). "
            "Caller must check for PM_CONSTANT_ID_UNSET before calling.");
    const pm_constant_t *constant = pm_parser_constant(parser, constantId);

    return cast_prism_string(pm_constant_start(constant), pm_constant_length(constant));
}

string_view Parser::extractString(pm_string_t *string) const {
    return cast_prism_string(pm_string_source(string), pm_string_length(string));
}

pm_location_t Parser::getZeroWidthLocation() const {
    return {.start = 0, .length = 0};
}

pm_location_t Parser::convertLocOffsets(core::LocOffsets loc) const {
    return {.start = loc.beginPos(), .length = loc.endPos() - loc.beginPos()};
}

vector<ParseError> Parser::collectErrors() {
    vector<ParseError> parseErrors{};
    parseErrors.reserve(pm_parser_errors_size(parser));

    for (auto *error = pm_parser_errors_first(parser); error != nullptr; error = pm_diagnostic_next(error)) {
        parseErrors.emplace_back(error->diag_id, pm_diagnostic_message(error), pm_diagnostic_location(error),
                                 pm_diagnostic_error_level(error));
    }

    return parseErrors;
}

vector<core::LocOffsets> Parser::collectCommentLocations() {
    vector<core::LocOffsets> commentLocations{};
    commentLocations.reserve(pm_parser_comments_size(parser));

    for (auto *comment = pm_parser_comments_first(parser); comment != nullptr; comment = pm_comment_next(comment)) {
        core::LocOffsets location = translateLocation(pm_comment_location(comment));

        commentLocations.push_back(location);
    }

    return commentLocations;
}

bool Parser::isTUntyped(pm_node_t *node) const {
    pm_call_node_t *call = down_cast<pm_call_node_t>(node);
    if (!call) {
        return false;
    }

    auto methodName = resolveConstant(call->name);

    return methodName == "untyped"sv && isT(call->receiver);
}

bool Parser::isT(pm_node_t *node) const {
    if (!node) {
        return false;
    }

    if (auto *constNode = down_cast<pm_constant_read_node_t>(node)) { // T
        return constNode->name != PM_CONSTANT_ID_UNSET && resolveConstant(constNode->name) == "T";
    } else if (auto *pathNode = down_cast<pm_constant_path_node_t>(node)) { // ::T
        return pathNode->parent == nullptr && pathNode->name != PM_CONSTANT_ID_UNSET &&
               resolveConstant(pathNode->name) == "T";
    }

    return false;
}

bool Parser::isSetterCall(pm_node_t *node) const {
    auto *call = down_cast<pm_call_node_t>(node);
    if (!call) {
        return false;
    }

    auto methodName = resolveConstant(call->name);

    return !methodName.empty() && methodName.back() == '=';
}

bool Parser::isSafeNavigationCall(pm_node_t *node) const {
    return isa_node<pm_call_node_t>(node) && PM_NODE_FLAG_P(node, PM_CALL_NODE_FLAGS_SAFE_NAVIGATION);
}

bool Parser::isMethodDefModifierCall(pm_node_t *node, const core::GlobalState &gs) const {
    auto *call = down_cast<pm_call_node_t>(node);
    if (!call) {
        return false;
    }

    // Must have no receiver (implicit self)
    if (call->receiver != nullptr) {
        return false;
    }

    // Must have exactly one argument
    if (call->arguments == nullptr || call->arguments->arguments.size != 1) {
        return false;
    }

    // That argument must be a method definition
    pm_node_t *arg = call->arguments->arguments.nodes[0];
    if (!isa_node<pm_def_node>(arg)) {
        return false;
    }

    auto methodName = resolveConstant(call->name);
    return gs.lookupNameUTF8(methodName).isMethodDefModifierName();
}

bool Parser::isAttrAccessorCall(pm_node_t *node) const {
    auto *call = down_cast<pm_call_node_t>(node);
    if (!call) {
        return false;
    }

    // Must have no receiver or self receiver
    if (call->receiver != nullptr && !isa_node<pm_self_node>(call->receiver)) {
        return false;
    }

    // Check if the method name is attr_reader, attr_writer, or attr_accessor
    auto methodName = resolveConstant(call->name);
    return methodName == "attr_reader"sv || methodName == "attr_writer"sv || methodName == "attr_accessor"sv;
}

string Parser::prettyPrint(pm_node_t *node) const {
    pm_buffer_t *buffer = pm_buffer_new();
    pm_prettyprint(buffer, parser, node);
    string result(pm_buffer_value(buffer), pm_buffer_length(buffer));
    pm_buffer_free(buffer);
    return result;
}
}; // namespace sorbet::parser::Prism
