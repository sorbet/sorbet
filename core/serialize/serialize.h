#ifndef SORBET_SERIALIZE_H
#define SORBET_SERIALIZE_H
#include "ast/ast.h"
#include "core/core.h"

namespace sorbet::core::serialize {
class Serializer {
public:
    static const uint32_t VERSION = 6;

    struct SerializedGlobalState {
        std::vector<uint8_t> symbolTableData;
        std::vector<uint8_t> nameTableData;
        std::vector<uint8_t> fileTableData;
    };

    // Serialize a global state.
    static SerializedGlobalState store(const GlobalState &gs);

    static std::string fileKey(const core::File &file);

    // Two compressed blocks: source identity and a tree-local dictionary, then file hash and AST.
    // Returns empty for a tree that cannot be cached, for example if it contains a non-synthetic symbol.
    static std::vector<uint8_t> storeTree(const core::File &file, const ast::ParsedFile &tree, const GlobalState &gs);

    struct TreeNameDictionary {
        // The AST block borrows the cache value. The caller must keep the read transaction alive.
        absl::Span<const uint8_t> ast;
        // Index zero is noName, including for trees that don't use names.
        std::vector<NameRef> names;
    };

    // Check the source before entering names. An empty AST span indicates a miss.
    static TreeNameDictionary loadTreeNameDictionary(GlobalState &gs, const core::File &file,
                                                     absl::Span<const uint8_t> data);
    // The dictionary's names must belong to gs.
    static ast::ExpressionPtr loadTreeWithNameDictionary(const GlobalState &gs, core::File &file,
                                                         const TreeNameDictionary &dictionary);

    // Load the global state out of buffers that contain the symbol table, name table, and file table. This is only
    // intended to be used for loading the payload out of buffers that are compiled in to the binary.
    static void loadGlobalState(GlobalState &gs, const uint8_t *const symbolTableData,
                                const uint8_t *const nameTableData, const uint8_t *const fileTableData);

    // Initialize only the symbol table of `gs` by deserializing the payload.
    static void loadSymbolTable(GlobalState &gs, const uint8_t *const symbolTableData);

    // Requires the current source length and hash to match before loading a cached tree. This avoids
    // using locations that could point past the end of the current file.
    static ast::ExpressionPtr loadTree(GlobalState &gs, core::File &file, absl::Span<const uint8_t> data);
};
}; // namespace sorbet::core::serialize

#endif
