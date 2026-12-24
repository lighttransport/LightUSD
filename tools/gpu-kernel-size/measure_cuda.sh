#!/usr/bin/env bash
# Measure lusdview's CUDA kernel: NVRTC PTX size and cold compile time, then
# ptxas (what the driver JIT does at module load) time, SASS size, registers.
#   measure_cuda.sh [SRC] [ARCH] [extra NVRTC options...]
# Needs CUDA (nvrtc + ptxas). CUDA_HOME defaults to /usr/local/cuda.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=${1:-$here/../../examples/lusdview/raytracer_kernel_src.txt}; shift || true
arch=${1:-90}; shift || true
C=${CUDA_HOME:-/usr/local/cuda}
out=${MEASURE_OUT:-$(mktemp -d)}
bin=$out/nvrtc_measure
c++ -O2 -std=c++17 "$here/nvrtc_measure.cc" -I"$C/include" -L"$C/lib64" -lnvrtc \
  -Wl,-rpath,"$C/lib64" -o "$bin"
"$bin" "$src" "$out/k.ptx" --arch "$arch" "$@"
t0=$(date +%s.%N)
"$C/bin/ptxas" -arch=sm_$arch -v "$out/k.ptx" -o "$out/k.cubin" 2> "$out/ptxas.log"
t1=$(date +%s.%N)
printf 'ptxas_s %.2f cubin_bytes %d\n' "$(echo "$t1 - $t0" | bc)" "$(stat -c %s "$out/k.cubin")"
grep -E "Compiling entry|Used [0-9]+ registers" "$out/ptxas.log" | paste - - | \
  sed -E 's/.*entry function .(\w+). for .(\w+).*Used ([0-9]+) registers.*/  \1: \3 registers/'
