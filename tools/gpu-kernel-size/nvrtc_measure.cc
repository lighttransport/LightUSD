// Compile lusdview's CUDA kernel source with NVRTC the way the renderer does
// and report PTX size, compile time and a per-function breakdown.
//
//   nvrtc_measure SRC.txt OUT.ptx [--arch N] [-DNAME[=V] ...] [--top K]
//
// Build: c++ -O2 -std=c++17 tools/gpu-kernel-size/nvrtc_measure.cc \
//          -I$CUDA/include -L$CUDA/lib64 -lnvrtc -o nvrtc_measure
// The per-function sizes are byte spans of each .entry/.func in the PTX:
// only functions NVRTC kept out of line appear separately.
#include <nvrtc.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

static void Normalize(std::string* s) {  // as NormalizeKernelSource()
  const char* close = ")CUDA\"";
  const char* open = "R\"CUDA(";
  for (size_t at = s->find(close); at != std::string::npos; at = s->find(close, at)) {
    size_t next = s->find(open, at + std::strlen(close));
    if (next == std::string::npos) break;
    s->erase(at, next + std::strlen(open) - at);
  }
}

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s SRC.txt OUT.ptx [--arch N] [-D...] [--top K]\n", argv[0]);
    return 2;
  }
  std::ifstream in(argv[1], std::ios::binary);
  if (!in) { std::fprintf(stderr, "cannot read %s\n", argv[1]); return 1; }
  std::stringstream ss; ss << in.rdbuf();
  std::string src = ss.str();
  Normalize(&src);
  // NVRTC reuses earlier results for identical preprocessed input: a unique
  // (unused) constant keeps every measurement a cold compile.
  src += "\n__device__ int luMeasureNonce" + std::to_string(
      std::chrono::steady_clock::now().time_since_epoch().count()) + ";\n";
  int arch = 90, top = 15;
  std::vector<std::string> opts;
  for (int i = 3; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--arch") && i + 1 < argc) arch = std::atoi(argv[++i]);
    else if (!std::strcmp(argv[i], "--top") && i + 1 < argc) top = std::atoi(argv[++i]);
    else opts.push_back(argv[i]);
  }
  opts.push_back("--gpu-architecture=compute_" + std::to_string(arch));
  opts.push_back("--use_fast_math");

  std::vector<const char*> co;
  for (auto& o : opts) co.push_back(o.c_str());

  nvrtcProgram prog;
  if (nvrtcCreateProgram(&prog, src.c_str(), "trace.cu", 0, nullptr, nullptr) != NVRTC_SUCCESS) {
    std::fprintf(stderr, "nvrtcCreateProgram failed\n");
    return 1;
  }
  auto t0 = std::chrono::steady_clock::now();
  nvrtcResult r = nvrtcCompileProgram(prog, (int)co.size(), co.data());
  double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  size_t logSize = 0;
  nvrtcGetProgramLogSize(prog, &logSize);
  if (r != NVRTC_SUCCESS) {
    std::string log(logSize, '\0');
    if (logSize) nvrtcGetProgramLog(prog, &log[0]);
    std::fprintf(stderr, "compile failed:\n%s\n", log.c_str());
    return 1;
  }
  size_t n = 0;
  nvrtcGetPTXSize(prog, &n);
  std::string ptx(n, '\0');
  nvrtcGetPTX(prog, &ptx[0]);
  nvrtcDestroyProgram(&prog);
  while (!ptx.empty() && ptx.back() == '\0') ptx.pop_back();
  std::ofstream(argv[2], std::ios::binary).write(ptx.data(), (std::streamsize)ptx.size());

  // Split the PTX at top-level .entry/.func declarations.
  struct Fn { std::string name; size_t bytes; bool entry; };
  std::vector<Fn> fns;
  size_t pos = 0, curStart = std::string::npos;
  std::string curName; bool curEntry = false;
  auto flush = [&](size_t end) {
    if (curStart != std::string::npos) fns.push_back({curName, end - curStart, curEntry});
  };
  while (pos < ptx.size()) {
    size_t eol = ptx.find('\n', pos);
    if (eol == std::string::npos) eol = ptx.size();
    std::string line = ptx.substr(pos, eol - pos);
    size_t e = line.find(".entry "), f = line.find(".func ");
    bool decl = (e != std::string::npos || f != std::string::npos) &&
                line.find("//") != 0 && line.rfind(';') != line.size() - 1;
    if (decl) {
      flush(pos);
      curStart = pos;
      curEntry = e != std::string::npos;
      // ".func (.param .b32 ret) name(" or ".entry name(": skip a return
      // parameter group, then take the identifier.
      size_t k = (e != std::string::npos ? e + 7 : f + 6);
      while (k < line.size() && line[k] == ' ') ++k;
      if (k < line.size() && line[k] == '(') {
        size_t close = line.find(')', k);
        k = close == std::string::npos ? line.size() : close + 1;
        while (k < line.size() && line[k] == ' ') ++k;
      }
      size_t endName = line.find_first_of("( \t", k);
      curName = line.substr(k, endName == std::string::npos ? std::string::npos : endName - k);
    }
    pos = eol + 1;
  }
  flush(ptx.size());
  std::sort(fns.begin(), fns.end(), [](const Fn& a, const Fn& b) { return a.bytes > b.bytes; });
  std::printf("ptx_bytes %zu compile_s %.2f functions %zu\n", ptx.size(), sec, fns.size());
  for (int i = 0; i < (int)fns.size() && i < top; ++i)
    std::printf("  %-6s %9zu  %s\n", fns[i].entry ? "entry" : "func", fns[i].bytes, fns[i].name.c_str());
  return 0;
}
