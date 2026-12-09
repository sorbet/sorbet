#ifndef SORBET_PARSER_PRISM_PARSER_H
#define SORBET_PARSER_PRISM_PARSER_H

#include <memory>
#include <string>
#include <vector>

extern "C" {
#include "prism.h"
#include "prism/internal/diagnostic.h"
}

#include "core/LocOffsets.h"
#include "core/SymbolRef.h"
#include "parser/Node.h" // To clarify: these are Sorbet Parser nodes, not Prism ones.

namespace sorbet::parser::Prism {

class Factory;
class ParseResult;

class ParseError {
public:
    ParseError(pm_diagnostic_id_t id, std::string message, pm_location_t location, pm_error_level_t level)
        : id(id), message(std::move(message)), location(location), level(level) {}

    pm_diagnostic_id_t id;
    std::string message;
    pm_location_t location;
    pm_error_level_t level;
};

class Parser final {
    // The version of Ruby syntax that we're parsing with Prism. This determines what syntax is supported or not.
    static constexpr std::string_view ParsedRubyVersion = "3.4.0";

    pm_arena_t *arena;
    pm_parser_t *parser;
    pm_options_t *options;

    // Tracks Prism constant nodes (by their `node_id`) that have already been resolved to a known Sorbet symbol.
    // The desugarer can directly emit resolved `ast::ConstantLit` nodes for these, instead of the usual
    // `ast::UnresolvedConstantLit` nodes.
    UnorderedMap<uint32_t, core::SymbolRef> resolvedConstants_;

    friend class ParseResult;
    friend class Factory;

public:
    Parser(std::string_view sourceCode) : arena(pm_arena_new()), parser(nullptr), options(pm_options_new()) {
        pm_options_version_set(options, ParsedRubyVersion.data(), ParsedRubyVersion.size());

        parser = pm_parser_new(arena, reinterpret_cast<const uint8_t *>(sourceCode.data()), sourceCode.size(), options);
    }

    ~Parser() {
        pm_parser_free(parser);
        pm_options_free(options);
        pm_arena_free(arena);
    }

    Parser(const Parser &) = delete;
    Parser &operator=(const Parser &) = delete;
    Parser(Parser &&) = delete;
    Parser &operator=(Parser &&) = delete;

    static Prism::ParseResult run(core::MutableContext ctx, bool preserveConcreteSyntax = false);
    core::LocOffsets translateLocation(pm_location_t location) const;
    core::LocOffsets translateLocation(const uint8_t *start, const uint8_t *end) const;
    std::string_view source() const;
    std::string_view resolveConstant(pm_constant_id_t constantId) const;
    std::string_view extractString(pm_string_t *string) const;
    std::string prettyPrint(pm_node_t *node) const;

    pm_location_t getZeroWidthLocation() const;
    pm_location_t convertLocOffsets(core::LocOffsets loc) const;

    bool isTUntyped(pm_node_t *node) const;
    bool isT(pm_node_t *node) const;
    bool isSetterCall(pm_node_t *node) const;
    bool isSafeNavigationCall(pm_node_t *node) const;
    bool isMethodDefModifierCall(pm_node_t *node, const core::GlobalState &gs) const;
    bool isAttrAccessorCall(pm_node_t *node) const;

    // Record that `node` should resolve to `symbol`. Returns the same node pointer, for convenience.
    pm_node_t *markResolved(pm_node_t *node, core::SymbolRef symbol) {
        ENFORCE(node != nullptr);
        resolvedConstants_[node->node_id] = symbol;
        return node;
    }

    // Returns the resolved Symbol for `node` (if there was one).
    core::SymbolRef getResolvedSymbol(const pm_node_t *node) const {
        auto it = resolvedConstants_.find(node->node_id);
        return it != resolvedConstants_.end() ? it->second : core::Symbols::noSymbol();
    }

private:
    std::vector<ParseError> collectErrors();
    std::vector<core::LocOffsets> collectCommentLocations();
    pm_parser_t *getRawParserPointer();
};

class ParseResult final {
    friend class Parser;
    friend class Translator;

    // The parser instance needs to outlive the AST, so we keep it together with the node in this parse result.
    std::unique_ptr<Parser> parser;

    // The root node, allocated by the parser.
    pm_node_t *node;

    std::vector<core::LocOffsets> commentLocations;

public:
    ParseResult(std::unique_ptr<Parser> parser, pm_node_t *node, std::vector<core::LocOffsets> commentLocations)
        : parser{std::move(parser)}, node{node}, commentLocations{std::move(commentLocations)} {}

    ~ParseResult() = default;

    ParseResult(ParseResult &&other) noexcept
        : parser{std::move(other.parser)}, node{other.node}, commentLocations{std::move(other.commentLocations)} {
        other.node = nullptr;
    }

    ParseResult &operator=(ParseResult &&other) noexcept {
        this->parser = std::move(other.parser);
        this->node = std::move(other.node);
        other.node = nullptr;
        this->commentLocations = std::move(other.commentLocations);
        return *this;
    }

    ParseResult(const ParseResult &) = delete;            // Copy constructor
    ParseResult &operator=(const ParseResult &) = delete; // Copy assignment

    pm_node_t *getRawNodePointer() const {
        return node;
    }

    std::string prettyPrint() const {
        return parser->prettyPrint(node);
    }

    const std::vector<core::LocOffsets> &getCommentLocations() const {
        return commentLocations;
    }

    Parser &getParser() {
        return *parser;
    }
};

} // namespace sorbet::parser::Prism
#endif // SORBET_PARSER_PRISM_PARSER_H
