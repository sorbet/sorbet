#include "core/FileSource.h"
#include "common/FileSystem.h"
#include "core/LocOffsets.h"
#include <cstring>

using namespace std;

namespace sorbet::core {

char *FileSource::allocate(size_t length) {
    if (length == 0) {
        return nullptr;
    }
    if (length >= INVALID_POS_LOC || length > SIZE_MAX - sizeof(Storage) - 1) [[unlikely]] {
        Exception::raise("File too large: {} bytes", length);
    }

    auto *block = ::operator new(Storage::totalSizeToAlloc<char>(length + 1));
    storage = new (block) Storage(static_cast<uint32_t>(length));
    auto *bytes = storage->getTrailingObjects<char>();
    bytes[length] = '\0';
    return bytes;
}

FileSource::FileSource(string_view source) {
    if (!source.empty()) {
        memcpy(allocate(source.size()), source.data(), source.size());
    }
}

FileSource FileSource::read(const FileSystem &fs, const string &path) {
    FileSource result;
    fs.readFileInto(path, [&](size_t length) { return result.allocate(length); });
    return result;
}

} // namespace sorbet::core
