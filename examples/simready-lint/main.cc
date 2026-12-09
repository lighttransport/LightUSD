// SPDX-License-Identifier: Apache-2.0
// simready-lint: sim-readiness report for a robot / articulated USD Physics asset
// (see src/tydra/simready-lint.hh and doc/simready-lint.md).
//
//   simready-lint INPUT.usd[a|c|z] [--json] [--max-per-rule N] [--fail-under SCORE] [--strict] [--affordances]
//
// Exit status: 0 clean, 1 errors found (or the score is below --fail-under, or warnings under --strict),
// 2 usage, 3 the stage could not be loaded.
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>

#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/simready-lint.hh"

namespace {
std::string Esc(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '"' || c == '\\') o += '\\', o += c;
    else if (c == '\n') o += "\\n";
    else if (static_cast<unsigned char>(c) < 0x20) o += ' ';
    else o += c;
  }
  return o;
}
}  // namespace

int main(int argc, char** argv) {
  using namespace lightusd::tydra;
  std::string input;
  SimReadyOptions opt;
  bool json = false, strict = false;
  size_t per_rule = 5;
  int fail_under = -1;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto number = [&](long* dst) {
      if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", a.c_str()); return false; }
      *dst = std::strtol(argv[++i], nullptr, 10);
      return true;
    };
    long n = 0;
    if (a == "--json") json = true;
    else if (a == "--strict") strict = true;
    else if (a == "--affordances") opt.check_affordances = true;
    else if (a == "--max-per-rule") { if (!number(&n)) return 2; per_rule = static_cast<size_t>(n < 0 ? 0 : n); }
    else if (a == "--fail-under") { if (!number(&n)) return 2; fail_under = static_cast<int>(n); }
    else if (a == "-h" || a == "--help") {
      std::puts("usage: simready-lint INPUT [--json] [--max-per-rule N] [--fail-under SCORE] [--strict] [--affordances]");
      return 0;
    } else if (!a.empty() && a[0] != '-' && input.empty()) input = a;
    else { std::fprintf(stderr, "unknown argument %s\n", a.c_str()); return 2; }
  }
  if (input.empty()) { std::fprintf(stderr, "usage: simready-lint INPUT [--json]\n"); return 2; }
  lightusd::Stage stage;
  std::string warn, err;
  if (!lightusd::LoadUSDComposed(input, &stage, &warn, &err)) {
    std::fprintf(stderr, "load failed: %s\n", err.c_str());
    return 3;
  }
  SimReadyReport report;
  if (!LintSimReady(stage, opt, &report, &err)) {
    std::fprintf(stderr, "lint failed: %s\n", err.c_str());
    return 3;
  }
  if (json) {
    std::printf("{\"input\":\"%s\",\"score\":%d,\"errors\":%zu,\"warnings\":%zu,\"infos\":%zu,\"bodies\":%zu,"
                "\"joints\":%zu,\"colliders\":%zu,\"articulations\":%zu,\"issues\":[",
                Esc(input).c_str(), report.score, report.errors, report.warnings, report.infos, report.bodies,
                report.joints, report.colliders, report.articulations);
    for (size_t i = 0; i < report.issues.size(); ++i) {
      const SimReadyIssue& s = report.issues[i];
      std::printf("%s{\"rule\":\"%s\",\"severity\":\"%s\",\"path\":\"%s\",\"message\":\"%s\"}", i ? "," : "",
                  s.rule.c_str(), LintSeverityName(s.severity), Esc(s.path).c_str(), Esc(s.message).c_str());
    }
    std::puts("]}");
  } else {
    std::printf("%s: score %d/100  (%zu errors, %zu warnings, %zu infos)  %zu bodies, %zu joints, %zu colliders, "
                "%zu articulations\n",
                input.c_str(), report.score, report.errors, report.warnings, report.infos, report.bodies, report.joints,
                report.colliders, report.articulations);
    std::map<std::string, size_t> shown, total;
    for (const SimReadyIssue& s : report.issues) ++total[s.rule];
    for (const SimReadyIssue& s : report.issues) {
      if (shown[s.rule]++ >= per_rule) continue;
      std::printf("  %-7s %-34s %s\n          %s\n", LintSeverityName(s.severity), s.rule.c_str(), s.path.c_str(),
                  s.message.c_str());
    }
    for (const auto& kv : total)
      if (kv.second > per_rule) std::printf("  ... %zu more %s\n", kv.second - per_rule, kv.first.c_str());
  }
  if (report.errors > 0) return 1;
  if (strict && report.warnings > 0) return 1;
  if (fail_under >= 0 && report.score < fail_under) return 1;
  return 0;
}
