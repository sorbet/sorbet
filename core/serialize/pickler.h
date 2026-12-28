#ifndef SORBET_PICKLER_H
#define SORBET_PICKLER_H

#include "absl/base/casts.h"
#include "absl/types/span.h"
#include "common/common.h"

namespace sorbet::core::serialize {
class Pickler {
    std::vector<uint8_t> data;
    uint8_t zeroCounter = 0;

public:
    // Save an offset, not a pointer: appending data can reallocate the output.
    size_t reserveBytes(size_t len);
    void setHashAt(size_t pos, uint32_t hash);
    void putU4(uint32_t u);
    void putU1(const uint8_t u);
    void putU8(const uint64_t i);
    void putS8(const int64_t i) {
        this->putU8(absl::bit_cast<uint64_t>(i));
    }
    void putStr(std::string_view s);
    void putBytes(absl::Span<const uint8_t> bytes);
    std::vector<uint8_t> result();
    Pickler() = default;
};

class UnPickler {
    int pos;
    uint8_t zeroCounter = 0;
    std::vector<uint8_t> data;

    UnPickler(size_t compressedSize, size_t uncompressedSize, const uint8_t *const compressed, spdlog::logger &tracer);

public:
    absl::Span<const uint8_t> getRawBytes(size_t len);
    uint32_t getU4();
    uint8_t getU1();
    uint64_t getU8();
    int64_t getS8() {
        return absl::bit_cast<int64_t>(this->getU8());
    }
    std::string_view getStr();
    absl::Span<const uint8_t> getBytes();

    // Create an UnPickler from the compressed data span.
    static UnPickler create(absl::Span<const uint8_t> bytes, spdlog::logger &tracer) {
        return createWithRemaining(bytes, tracer).first;
    }

    // Create an UnPickler from the input span, and return the span of data that wasn't consumed.
    static std::pair<UnPickler, absl::Span<const uint8_t>> createWithRemaining(absl::Span<const uint8_t> bytes,
                                                                               spdlog::logger &tracer);
};

} // namespace sorbet::core::serialize
#endif
