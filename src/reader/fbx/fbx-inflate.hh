// SPDX-License-Identifier: Apache-2.0
#pragma once
// Bounded zlib (RFC 1950) / raw deflate (RFC 1951) decoder for FBX arrays.
// Decodes into a caller-sized buffer: output beyond `out_size` is an error,
// so a hostile stream can never allocate or write more than the caller
// budgeted. No dynamic allocation.
#include <cstddef>
#include <cstdint>

namespace lightusd {
namespace fbx {

// Decode a zlib stream (2-byte header, deflate data, Adler-32 trailer) into
// out[0, out_size). Succeeds only when the stream decodes to exactly
// `out_size` bytes and the checksum matches. `why` (may be null) receives a
// static error string.
bool ZlibDecode(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size,
                const char** why);

}  // namespace fbx
}  // namespace lightusd
