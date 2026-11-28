// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <string>
#include <vector>

namespace lightusd { namespace tydra {

// Canonical-dump differential. `a`/`b` are outputs of DumpRenderScene.
// Returns empty when equivalent (byte-identical canonical JSON); otherwise a
// list of human-readable differences. A documented behavior-change ledger
// (doc/tydra-refactor/behavior-ledger.md) records intentional breaks.
std::vector<std::string> DiffRenderSceneDumps(const std::string& a, const std::string& b);

}} // namespace lightusd::tydra
