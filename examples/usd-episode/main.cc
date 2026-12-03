// SPDX-License-Identifier: Apache-2.0
// usd-episode: write a rollout table (CSV) as USD time samples over a robot stage (see src/tydra/episode.hh).
//
//   usd-episode ROBOT.usd[a|c|z] TRAJECTORY.csv -o EPISODE.usda [--fps N] [--degrees]
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/episode.hh"

int main(int argc, char** argv) {
  using namespace lightusd::tydra;
  std::string robot, csv_path, output;
  EpisodeOptions opt;
  const char* usage = "usage: usd-episode ROBOT TRAJECTORY.csv -o EPISODE.usda [--fps N] [--degrees]";
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "-h" || a == "--help") { std::puts(usage); return 0; }
    if (a == "--degrees") { opt.angles_in_degrees = true; continue; }
    if (a == "-o" || a == "--output" || a == "--fps") {
      if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", a.c_str()); return 2; }
      const std::string v = argv[++i];
      if (a == "--fps") opt.fps = std::strtod(v.c_str(), nullptr);
      else output = v;
    } else if (!a.empty() && a[0] != '-' && robot.empty()) robot = a;
    else if (!a.empty() && a[0] != '-' && csv_path.empty()) csv_path = a;
    else { std::fprintf(stderr, "unknown argument %s\n%s\n", a.c_str(), usage); return 2; }
  }
  if (robot.empty() || csv_path.empty() || output.empty()) { std::fprintf(stderr, "%s\n", usage); return 2; }
  std::ifstream f(csv_path, std::ios::binary);
  if (!f) { std::fprintf(stderr, "cannot read %s\n", csv_path.c_str()); return 1; }
  std::stringstream ss;
  ss << f.rdbuf();
  lightusd::Stage stage;
  std::string warn, err;
  if (!lightusd::LoadUSDComposed(robot, &stage, &warn, &err)) { std::fprintf(stderr, "load failed: %s\n", err.c_str()); return 1; }
  EpisodeResult res;
  if (!BuildEpisodeLayer(stage, ss.str(), opt, &res, &err)) { std::fprintf(stderr, "failed: %s\n", err.c_str()); return 1; }
  for (const std::string& w : res.warnings) std::fprintf(stderr, "warning: %s\n", w.c_str());
  std::ofstream(output, std::ios::binary) << res.layer;
  std::printf("%zu frames x %zu channels, time codes %g..%g at %g/s -> %s\n", res.frames, res.channels, res.start_time_code,
              res.end_time_code, opt.fps, output.c_str());
  return 0;
}
