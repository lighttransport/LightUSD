// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#pragma once
// Private shared state for the writer phases. No public header depends on it.
#include "crate-writer.hh"
#include "layer/int64-listop.hh"
#include "layer/listop-field-table.hh"
#include "layer/array-edit.hh"
#include "layer/arc-reference.hh"
#include "prim/relocate-path.hh"
#include "parser/lexer.hh"
#include "parser/value-parser.hh"
#include "crate-data-source.hh"
#include "crate-timing.hh"
#include "memory-trim.hh"
#include "variant-holders.hh"
#include "crate-writer-types.hh"
#include "lazy-array.hh"
#include "core/safe-arithmetic.hh"
#include "core/offset-index.hh"
#include "stream-writer.hh"
#include "layer/property-index.hh"
#include "parser/ascii-parser.hh"
#include "types/spline.hh"
#include "types/type-id.hh"
#include "writer/value-printer.hh"
#include <unordered_map>
#include <unordered_set>
#include <map>
#include <deque>
#include <limits>
#include <algorithm>
#include <array>
#include <cstring>
#include <string_view>
#include <type_traits>
#include <cstdio>
#include <atomic>  // also used by single-thread fallbacks of parallel loops
#if defined(LIGHTUSD_ENABLE_THREAD)
#include <thread>
#include <condition_variable>
#include <mutex>
#endif

// SpillVec: the append-only structural columns (fields, fieldsets, specs) in
// the batched write may push committed prefixes to an unlinked spill file.
#include "spill-array.hh"
#if !defined(_WIN32) && !defined(LIGHTUSD_NO_MMAP) && \
    !defined(__EMSCRIPTEN__) && !defined(__wasi__) && \
    (defined(__unix__) || defined(__APPLE__) || defined(__linux__))
#define LIGHTUSD_PLAN_HAVE_MMAP 1
#endif

// LZ4 for compression
#include "lz4/lz4.h"

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace lightusd {
#include "crate-writer-impl.inc"
}  // namespace lightusd
