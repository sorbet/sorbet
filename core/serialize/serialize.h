#ifndef SORBET_SERIALIZE_H
#define SORBET_SERIALIZE_H
#include "ast/ast.h"
#include "core/core.h"

namespace sorbet::core::serialize {
class Serializer {
public:
    static constexpr std::string_view NAME_TABLE_UUID_KEY = "NameTableUUID";
    static constexpr std::string_view NAME_TABLE_DIFF_COUNT_AND_HASH_SIZE_KEY = "NameTableDiffCountAndHashSize";

    static std::string nameTableDiffKey(uint32_t index);

    // Serialize only the UUID from a global state.
    static std::vector<uint8_t> storeUUID(const GlobalState &gs);

    static std::vector<uint8_t> storeNameTableDiff(const GlobalState &gs);

    static void loadAndAppendNameTableDiff(GlobalState &gs, absl::Span<const uint8_t> data);

    static std::vector<uint8_t> storeNameTableDiffCountAndHashSize(uint32_t count, const GlobalState &gs);
    static uint32_t loadNameTableDiffCountAndResizeNamesHash(GlobalState &gs, absl::Span<const uint8_t> data);

    struct SerializedGlobalState {
        std::vector<uint8_t> symbolTableData;
        std::vector<uint8_t> nameTableData;
        std::vector<uint8_t> fileTableData;
    };

    // Serialize a global state.
    static SerializedGlobalState store(const GlobalState &gs);

    static std::string fileKey(const core::File &file);

    // Two compressed blocks: source identity and a tree-local dictionary, then file hash and AST.
    // A null AST is serialized as a record that loads back as nullptr.
    static std::vector<uint8_t> storeTree(const GlobalState &gs, const core::File &file, const ast::ParsedFile &tree);

    struct TreeNameDictionary {
        // Index zero is noName, including for trees that don't use names.
        std::vector<NameRef> names;

        // The AST block borrows the cache value. The caller must keep the kvstore read transaction alive to ensure that
        // the Span remains valid.
        absl::Span<const uint8_t> ast;

    };

    // Check the source before entering names. An empty AST span indicates a miss.
    static TreeNameDictionary loadTreeNameDictionary(GlobalState &gs, const core::File &file,
                                                     absl::Span<const uint8_t> data);
    // The dictionary's names must belong to gs.
    static ast::ExpressionPtr loadTreeWithNameDictionary(const GlobalState &gs, core::File &file,
                                                         const TreeNameDictionary &dictionary);

    // Load the global state out of buffers that contain the symbol table, name table, and file table. This is only
    // intended to be used for loading the payload out of buffers that are compiled in to the binary.
    static void loadGlobalState(GlobalState &gs, absl::Span<const uint8_t> symbolTableData,
                                absl::Span<const uint8_t> nameTableData, absl::Span<const uint8_t> fileTableData);

    // Initialize only the symbol table of `gs` by deserializing the payload.
    static void loadSymbolTable(GlobalState &gs, absl::Span<const uint8_t> symbolTableData);

    static uint32_t loadGlobalStateUUID(const GlobalState &gs, absl::Span<const uint8_t> data);

    // Loads a cached AST, enters its names into gs, and restores the cached FileHash on file.
    // The on-disk cache is keyed by path, so return nullptr if the stored source hash or length
    // differs from the current file. The length check protects against a hash collision with a
    // shorter file: cached AST locations could otherwise point past the end of the current source.
    static ast::ExpressionPtr loadTree(GlobalState &gs, core::File &file, absl::Span<const uint8_t> data);
};
}; // namespace sorbet::core::serialize

#endif
