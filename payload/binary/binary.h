#ifndef SORBET_PAYLOAD_H
#define SORBET_PAYLOAD_H

#include "absl/types/span.h"
#include "common/common.h"

extern const absl::Span<const uint8_t> PAYLOAD_SYMBOL_TABLE;
extern const absl::Span<const uint8_t> PAYLOAD_NAME_TABLE;
extern const absl::Span<const uint8_t> PAYLOAD_FILE_TABLE;
extern const bool PAYLOAD_EMPTY;

#endif // SORBET_PAYLOAD_H
