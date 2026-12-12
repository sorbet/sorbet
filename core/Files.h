#ifndef SORBET_AST_FILES_H
#define SORBET_AST_FILES_H

#include "core/FileRef.h"
#include "core/FileSource.h"
#include "core/LocOffsets.h"
#include "core/Names.h"
#include "core/StrictLevel.h"
#include "xxhash.h"
#include <array>
#include <string>
#include <string_view>

namespace sorbet::core {
class GlobalState;
struct LocalSymbolTableHashes;
struct FileHash;
namespace serialize {
class SerializerImpl;
}

class File final {
public:
    enum class Type : uint8_t {
        NotYetRead,
        PayloadGeneration, // Files marked during --store-state
        Payload,           // Files loaded from the binary payload
        Normal,
    };

    // Epoch is _only_ used in LSP mode. Do not depend on it elsewhere.
    // TODO(jvilk): Delurk epoch usage and use something like pointer equality to check if a file has changed.
    const uint32_t epoch;

    friend class GlobalState;
    friend class ::sorbet::core::serialize::SerializerImpl;

    static StrictLevel fileStrictSigil(std::string_view source);

    std::string_view path() const;
    std::string_view source() const;
    // Should be used in preference to `source().size()`, as future changes to `source()`
    // may require re-materialization of the source from some other location.
    size_t sourceSize() const;
    Type sourceType;

    bool isPayload() const;
    bool isRBI() const;
    bool isStdlib() const;

    bool permitOverloadDefinitions() const;

    static bool isRBIPath(std::string_view path);
    static bool isPackagePath(std::string_view path);

    bool hasPackageRbPath() const;
    bool isPackage(const GlobalState &gs) const;
    // Whether the file may contain `T::Descendants.register` calls. If `--descendants-registry-filename` was passed,
    // that's a file with that name (with `packagesEnabled`) or at that path (without it), and otherwise any RBI file.
    //
    // `packagesEnabled` is passed explicitly because the packager options may not have been set on `gs` yet.
    bool hasDescendantsRegistryPath(const GlobalState &gs, bool packagesEnabled) const;

    // Whether the file is open in the LSP client. (Always false if not running under LSP.)
    bool isOpenInClient() const;
    // Set whether the file is open in the LSP client. Should only be used by LSPPreprocessor when
    // creating files using the set of openFiles.
    void setIsOpenInClient(bool isOpenInClient);

    // flag accessors
    // TODO(jez) Delete this, replace with configurable patterns or accessing the packageDB
    bool isPackagedTest() const;

    bool hasIndexErrors() const;
    void setHasIndexErrors(bool value);

    File(std::string &&path, std::string_view source, Type sourceType, uint32_t epoch = 0);
    File(std::string &&path, FileSource source, Type sourceType, uint32_t epoch = 0);
    File(File &&other) = delete;
    File(const File &other) = delete;
    File() = delete;
    std::unique_ptr<File> deepCopy(GlobalState &) const;

    // Maps a 0-indexed line number to the offset of the end of the line
    //
    // If the line ends with the end of the file, then the offset points to the end of the file
    // If the line ends with a newline character, then the offset points to the newline character.
    //
    // This means that for a file contents like "foo\n", this is considered two lines:
    // - line 0: "foo"
    // - line 1: ""
    absl::Span<const uint32_t> lineBreaks() const;
    int lineCount() const;
    StrictLevel minErrorLevel() const;

    /** Given a 1-based line number, returns a string view of the line. */
    std::string_view getLine(int i) const;

    void setFileHash(std::unique_ptr<const FileHash> hash);
    const std::shared_ptr<const FileHash> &getFileHash() const;

    static constexpr std::string_view URL_PREFIX = "https://github.com/sorbet/sorbet/tree/master/";
    static std::string censorFilePathForSnapshotTests(std::string_view orig);

    // Returns the hash of the file content. Requires that the file has been read.
    absl::Span<const uint8_t> sourceHash() const;

private:
    struct Flags {
        // some reasonable invariants don't hold for invalid files
        bool hasIndexErrors : 1;
        // only relevant in --sorbet-packages mode: is the file contained in a `/test/` directory?
        bool isTestPath : 1;
        // only relevant in --sorbet-packages mode: is the file a `.test.rb` file?
        bool isTestFile : 1;
        // Caches whether the file's path ends with `__package.rb`. Should not be accessed directly
        // unless we've already also checked whether `--sorbet-packages` is enabled.
        bool hasPackageRbPath : 1;
        // Documented on public accessors
        bool isOpenInClient : 1;

        Flags(std::string_view path);
    };
    CheckSize(Flags, 1, 1);

    Flags flags;

    const std::string path_;
    const FileSource source_;

    // This is always a pure function of the `source_` string, so it is computed lazily, thus the
    // `mutable`. We generally don't need `lineBreaks_` for every file, unless we're showing errors
    // for that file, and computing lazily allows saving space.
    mutable std::shared_ptr<std::vector<uint32_t>> lineBreaks_;

    // This is the XXH128 hash of the source, lazily computed.
    mutable XXH128_hash_t sourceHash_;

    mutable bool sourceHashComputed_ = false;
    mutable StrictLevel minErrorLevel_ = StrictLevel::Max;

public:
    const StrictLevel originalSigil;
    StrictLevel strictLevel;

private:
    std::shared_ptr<const FileHash> hash_;
};

CheckSize(File, 96, 8);

template <typename H> H AbslHashValue(H h, const FileRef &m) {
    return H::combine(std::move(h), m.id());
}
} // namespace sorbet::core
#endif // SORBET_AST_FILES_H
