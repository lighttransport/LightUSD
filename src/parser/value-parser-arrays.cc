// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - Value Parser implementation

#include "value-parser.hh"
#include "value-parser-numeric.hh"
#include "strfmt.hh"
#include "lexer.hh"
#include "crate/crate-format.hh"
#include "crate/lazy-array.hh"
#include "types/type-info.hh"
#include "types/array-builder.hh"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(LIGHTUSD_ENABLE_THREAD)
#include <thread>
#endif

namespace lightusd {
using value_parser_detail::DecimalToI64;
using value_parser_detail::DecimalToI32;
using value_parser_detail::IsDecimalIntToken;
using value_parser_detail::DecimalToU32;
using value_parser_detail::DecimalToU64;
using value_parser_detail::FastFloatParse;
using value_parser_detail::FastFloatParseToken;

#include "value-parser-arrays.inc"

#if defined(LIGHTUSD_ENABLE_THREAD)
int ResolveUsdaParseThreads(int requested) {
  return ResolveParseThreads(requested);
}
#endif
}  // namespace lightusd
