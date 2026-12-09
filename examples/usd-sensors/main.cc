// SPDX-License-Identifier: Apache-2.0
// usd-sensors: ground-truth camera AOVs, LiDAR scans and rangefinders (see src/tydra/sensor-cast.hh).
//
//   usd-sensors camera STAGE --camera PATH [--size WxH] [--time T] [--time1 T1] -o PREFIX
//       PREFIX_depth.pfm _range.pfm _normal.pfm _instance.pgm _semantic.pgm _affordance.pgm [_flow.pfm] PREFIX_legend.json
//   usd-sensors lidar STAGE --sensor PATH [--elevations a,b,..|--rings N --elev MIN:MAX] [--azimuth-count N]
//       [--azimuth MIN:MAX] [--range MIN:MAX] [--noise S] [--dropout P] [--seed N] [--time T] -o scan.ply
//   usd-sensors range STAGE SITE_PATH... [--cutoff C] [--time T]       (JSON: MuJoCo rangefinder distances, -1 = no hit)
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/sensor-cast.hh"

namespace {
const char* kUsage =
    "usage: usd-sensors camera STAGE --camera PATH [--size WxH] [--time T] [--time1 T1] -o PREFIX\n"
    "       usd-sensors lidar STAGE --sensor PATH [--elevations a,b,..|--rings N --elev MIN:MAX] [--azimuth-count N]\n"
    "                         [--azimuth MIN:MAX] [--range MIN:MAX] [--noise S] [--dropout P] [--seed N] [--time T] -o scan.ply\n"
    "       usd-sensors range STAGE SITE_PATH... [--cutoff C] [--time T]";

bool Pair(const std::string& s, double* a, double* b, char sep = ':') {
  const size_t c = s.find(sep);
  if (c == std::string::npos) return false;
  *a = std::strtod(s.substr(0, c).c_str(), nullptr);
  *b = std::strtod(s.substr(c + 1).c_str(), nullptr);
  return true;
}

void WritePfm(const std::string& path, int w, int h, int channels, const std::vector<float>& data) {
  std::ofstream f(path, std::ios::binary);
  f << (channels == 1 ? "Pf" : "PF") << "\n" << w << " " << h << "\n-1.0\n";
  for (int y = h - 1; y >= 0; --y)  // PFM stores rows bottom to top
    f.write(reinterpret_cast<const char*>(&data[static_cast<size_t>(y) * static_cast<size_t>(w) * static_cast<size_t>(channels)]),
            static_cast<std::streamsize>(sizeof(float) * static_cast<size_t>(w) * static_cast<size_t>(channels)));
}

void WritePgm16(const std::string& path, int w, int h, const std::vector<uint32_t>& data) {
  std::ofstream f(path, std::ios::binary);
  f << "P5\n" << w << " " << h << "\n65535\n";
  for (uint32_t v : data) {
    const unsigned char b[2] = {static_cast<unsigned char>((v > 65535 ? 65535 : v) >> 8), static_cast<unsigned char>(v & 255)};
    f.write(reinterpret_cast<const char*>(b), 2);
  }
}

std::string Esc(const std::string& s) {
  std::string o;
  for (char c : s) o += (c == '"' || c == '\\') ? std::string("\\") + c : std::string(1, c);
  return o;
}
}  // namespace

int main(int argc, char** argv) {
  using namespace lightusd::tydra;
  if (argc < 3) { std::fprintf(stderr, "%s\n", kUsage); return 2; }
  const std::string mode = argv[1], stage_path = argv[2];
  std::string camera, sensor, out;
  CameraOptions co;
  LidarSpec ls;
  ls.elevations_deg = {-15, -10, -5, 0, 5, 10, 15};
  double cutoff = 0, time = 0;
  int rings = 0;
  double elev_lo = -15, elev_hi = 15;
  std::vector<std::string> sites;
  for (int i = 3; i < argc; ++i) {
    const std::string a = argv[i];
    if (mode == "range" && !a.empty() && a[0] != '-') { sites.push_back(a); continue; }
    if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n%s\n", a.c_str(), kUsage); return 2; }
    const std::string v = argv[++i];
    double x, y;
    if (a == "--camera") camera = v;
    else if (a == "--sensor") sensor = v;
    else if (a == "-o" || a == "--output") out = v;
    else if (a == "--size") { if (!Pair(v, &x, &y, 'x')) return std::fprintf(stderr, "--size expects WxH\n"), 2; co.width = static_cast<int>(x), co.height = static_cast<int>(y); }
    else if (a == "--time") time = co.time = std::strtod(v.c_str(), nullptr);
    else if (a == "--time1") co.time1 = std::strtod(v.c_str(), nullptr), co.with_flow = true;
    else if (a == "--cutoff") cutoff = std::strtod(v.c_str(), nullptr);
    else if (a == "--elevations") { ls.elevations_deg.clear(); std::stringstream ss(v); std::string t; while (std::getline(ss, t, ',')) ls.elevations_deg.push_back(std::strtod(t.c_str(), nullptr)); }
    else if (a == "--rings") rings = std::atoi(v.c_str());
    else if (a == "--elev") { if (!Pair(v, &elev_lo, &elev_hi)) return std::fprintf(stderr, "--elev expects MIN:MAX\n"), 2; }
    else if (a == "--azimuth-count") ls.azimuth_count = std::atoi(v.c_str());
    else if (a == "--azimuth") { if (!Pair(v, &ls.azimuth_min_deg, &ls.azimuth_max_deg)) return std::fprintf(stderr, "--azimuth expects MIN:MAX\n"), 2; }
    else if (a == "--range") { if (!Pair(v, &ls.range_min, &ls.range_max)) return std::fprintf(stderr, "--range expects MIN:MAX\n"), 2; }
    else if (a == "--noise") ls.noise.sigma = std::strtod(v.c_str(), nullptr);
    else if (a == "--dropout") ls.noise.dropout = std::strtod(v.c_str(), nullptr);
    else if (a == "--seed") ls.noise.seed = std::strtoull(v.c_str(), nullptr, 10);
    else { std::fprintf(stderr, "unknown argument %s\n%s\n", a.c_str(), kUsage); return 2; }
  }
  if (rings > 0) {
    ls.elevations_deg.clear();
    for (int r = 0; r < rings; ++r) ls.elevations_deg.push_back(rings == 1 ? elev_lo : elev_lo + (elev_hi - elev_lo) * r / (rings - 1));
  }
  lightusd::Stage stage;
  std::string warn, err;
  if (!lightusd::LoadUSDComposed(stage_path, &stage, &warn, &err)) { std::fprintf(stderr, "load failed: %s\n", err.c_str()); return 1; }

  if (mode == "camera") {
    if (camera.empty() || out.empty()) { std::fprintf(stderr, "%s\n", kUsage); return 2; }
    CameraImages im;
    std::vector<std::string> inst, labels;
    if (!RenderCameraImages(stage, camera, co, &im, &inst, &labels, &err)) { std::fprintf(stderr, "failed: %s\n", err.c_str()); return 1; }
    WritePfm(out + "_depth.pfm", im.width, im.height, 1, im.depth);
    WritePfm(out + "_range.pfm", im.width, im.height, 1, im.range);
    WritePfm(out + "_normal.pfm", im.width, im.height, 3, im.normal);
    WritePgm16(out + "_instance.pgm", im.width, im.height, im.instance);
    WritePgm16(out + "_semantic.pgm", im.width, im.height, im.semantic);
    WritePgm16(out + "_affordance.pgm", im.width, im.height, im.affordance);
    if (co.with_flow) {
      std::vector<float> f3;
      for (size_t k = 0; k < im.flow.size(); k += 2) f3.insert(f3.end(), {im.flow[k], im.flow[k + 1], 0.f});
      WritePfm(out + "_flow.pfm", im.width, im.height, 3, f3);
    }
    std::ofstream j(out + "_legend.json", std::ios::binary);
    j << "{\"instance\":{";
    for (size_t k = 0; k < inst.size(); ++k) j << (k ? "," : "") << "\"" << k + 1 << "\":\"" << Esc(inst[k]) << "\"";
    j << "},\"semantic\":{";
    for (size_t k = 0; k < labels.size(); ++k) j << (k ? "," : "") << "\"" << k + 1 << "\":\"" << Esc(labels[k]) << "\"";
    j << "},\"affordance\":{";
    for (size_t k = 0; k < im.affordance_paths.size(); ++k) j << (k ? "," : "") << "\"" << k + 1 << "\":\"" << Esc(im.affordance_paths[k]) << "\"";
    j << "}}\n";
    std::printf("%dx%d camera AOVs -> %s_*\n", im.width, im.height, out.c_str());
    return 0;
  }
  if (mode == "lidar") {
    if (sensor.empty() || out.empty()) { std::fprintf(stderr, "%s\n", kUsage); return 2; }
    std::vector<LidarPoint> pts;
    if (!LidarScan(stage, sensor, ls, time, &pts, nullptr, &err)) { std::fprintf(stderr, "failed: %s\n", err.c_str()); return 1; }
    std::ofstream f(out, std::ios::binary);
    f << "ply\nformat ascii 1.0\nelement vertex " << pts.size()
      << "\nproperty float x\nproperty float y\nproperty float z\nproperty float range\nproperty float intensity\nproperty int ring\nend_header\n";
    for (const LidarPoint& p : pts)
      f << p.xyz[0] << " " << p.xyz[1] << " " << p.xyz[2] << " " << p.range << " " << p.intensity << " " << p.ring << "\n";
    std::printf("%zu points (%zu rings x %d azimuth steps) -> %s\n", pts.size(), ls.elevations_deg.size(), ls.azimuth_count, out.c_str());
    return 0;
  }
  if (mode == "range") {
    if (sites.empty()) { std::fprintf(stderr, "%s\n", kUsage); return 2; }
    SensorScene scene;
    if (!SensorScene::Build(stage, time, &scene, &err)) { std::fprintf(stderr, "failed: %s\n", err.c_str()); return 1; }
    std::printf("{\"ranges\":{");
    for (size_t i = 0; i < sites.size(); ++i) {
      double f[16];
      if (!SensorFrame(stage, sites[i], time, f, &err)) { std::fprintf(stderr, "failed: %s\n", err.c_str()); return 1; }
      std::printf("%s\"%s\":%.12g", i ? "," : "", Esc(sites[i]).c_str(), RangefinderCast(scene, f, cutoff));
    }
    std::puts("}}");
    return 0;
  }
  std::fprintf(stderr, "%s\n", kUsage);
  return 2;
}
