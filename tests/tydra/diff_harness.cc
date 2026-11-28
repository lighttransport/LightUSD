// SPDX-License-Identifier: Apache-2.0
#include "diff_harness.hh"

#include <sstream>

namespace lightusd { namespace tydra {

std::vector<std::string> DiffRenderSceneDumps(const std::string& a, const std::string& b) {
  std::vector<std::string> diffs;
  if (a == b) return diffs;
  std::istringstream la(a), lb(b);
  std::string sa, sb;
  size_t line = 1;
  while (true) {
    bool oka = static_cast<bool>(std::getline(la, sa));
    bool okb = static_cast<bool>(std::getline(lb, sb));
    if (!oka && !okb) break;
    if (oka != okb || sa != sb) {
      std::ostringstream os;
      os << "line " << line << ":\n- " << (oka ? sa : std::string("<eof>"))
         << "\n+ " << (okb ? sb : std::string("<eof>"));
      diffs.push_back(os.str());
      // Keep reporting; callers can truncate. Canonical output makes lines stable.
    }
    ++line;
  }
  return diffs;
}

}} // namespace lightusd::tydra
