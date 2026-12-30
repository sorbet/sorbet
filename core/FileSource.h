#ifndef SORBET_CORE_FILE_SOURCE_H
#define SORBET_CORE_FILE_SOURCE_H

#include "core/Refcounting.h"
#include "core/TrailingObjects.h"

namespace sorbet {
class FileSystem;
}

namespace sorbet::core {

// Immutable source bytes. Copies retain the same storage; an empty source needs no allocation.
class FileSource final {
    struct Storage final : RefCounted<Storage>, TrailingObjects<Storage, char> {
        const uint32_t length;
        explicit Storage(uint32_t length) : length(length) {}
        static void operator delete(void *ptr) noexcept {
            ::operator delete(ptr);
        }
    };
    CheckSize(Storage, 8, 4);

    RefPtr<Storage> storage;
    // Used only during construction. The terminator is outside the writable range.
    char *allocate(size_t length);

public:
    FileSource() = default;
    explicit FileSource(std::string_view source);
    static FileSource read(const FileSystem &fs, const std::string &path);

    size_t size() const {
        return storage ? storage->length : 0;
    }

    std::string_view view() const {
        return storage ? std::string_view(storage->getTrailingObjects<char>(), storage->length) : std::string_view("");
    }
};

} // namespace sorbet::core

#endif
