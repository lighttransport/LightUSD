#!/usr/bin/env bash
#
# Driver-level regression coverage for the native lusdzconvert executable.
# Includes core material deduplication and binding retargeting.
#
# Usage: run-lusdzconvert-regression.sh <lusdzconvert> <lusdcat> <project-source-dir>

set -u

LUSDZCONVERT="${1:?usage: run-lusdzconvert-regression.sh <lusdzconvert> <lusdcat> <srcdir>}"
LUSDCAT="${2:?usage: run-lusdzconvert-regression.sh <lusdzconvert> <lusdcat> <srcdir>}"
SRCDIR="${3:?usage: run-lusdzconvert-regression.sh <lusdzconvert> <lusdcat> <srcdir>}"
FIXTURE="${SRCDIR}/tests/legacy/unit/fixtures/usdzconvert-regression-textured-two-materials.usda"

if [ ! -x "${LUSDZCONVERT}" ]; then
  echo "FAIL: lusdzconvert not executable: ${LUSDZCONVERT}"
  exit 1
fi
if [ ! -x "${LUSDCAT}" ]; then
  echo "FAIL: lusdcat not executable: ${LUSDCAT}"
  exit 1
fi
if [ ! -f "${FIXTURE}" ]; then
  echo "FAIL: fixture not found: ${FIXTURE}"
  exit 1
fi

WORK="$(mktemp -d)"
trap 'rm -rf "${WORK}"' EXIT

cp "${FIXTURE}" "${WORK}/scene.usda" || exit 1

# 1x1 transparent PNG, generated at test time to keep the fixture text-only.
if command -v base64 >/dev/null 2>&1; then
  printf '%s' 'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGNgYGD4DwABBAEAgi7R9wAAAABJRU5ErkJggg==' \
    | base64 -d > "${WORK}/Texture.png" 2>/dev/null
else
  echo "FAIL: base64 command is required by this regression"
  exit 1
fi

OUT_USDZ="${WORK}/out.usdz"
OUT_USDA="${WORK}/out.usda"

if ! "${LUSDZCONVERT}" "${WORK}/scene.usda" "${OUT_USDZ}" \
    -textureFormat jpeg -optimizeMaterials dedupe >/dev/null 2>&1; then
  echo "FAIL: lusdzconvert conversion failed"
  exit 1
fi

if [ ! -s "${OUT_USDZ}" ]; then
  echo "FAIL: lusdzconvert produced no output"
  exit 1
fi

if ! "${LUSDCAT}" --rewrite-layer "${OUT_USDZ}" -o "${OUT_USDA}" >/dev/null 2>&1; then
  echo "FAIL: lusdcat failed to read converted USDZ"
  exit 1
fi

if ! grep -q 'Texture.jpg' "${OUT_USDA}"; then
  echo "FAIL: converted layer did not remap texture asset to JPEG"
  grep 'inputs:file' "${OUT_USDA}" || true
  exit 1
fi

if grep -q 'Texture.png' "${OUT_USDA}"; then
  echo "FAIL: converted layer retained stale PNG texture reference"
  grep 'inputs:file' "${OUT_USDA}" || true
  exit 1
fi

if grep -q 'def Material "MatB"' "${OUT_USDA}" ||
   grep -q '</Root/MatB' "${OUT_USDA}"; then
  echo "FAIL: duplicate material or stale binding remains"
  exit 1
fi
if [ "$(grep -c 'def Material ' "${OUT_USDA}")" -ne 1 ]; then
  echo "FAIL: expected exactly one deduplicated material"
  exit 1
fi

# Exercise both package root formats and both flat-output paths. A directory
# input must resolve the same root and assets as the explicit layer path.
mkdir "${WORK}/outputs" || exit 1
mv "${OUT_USDZ}" "${OUT_USDA}" "${WORK}/outputs/" || exit 1
for format in usda usdc; do
  for output in usdz "${format}"; do
    converted="${WORK}/outputs/converted-${format}.${output}"
    log="${WORK}/convert.log"
    if ! "${LUSDZCONVERT}" "${WORK}" "${converted}" \
        --outputFormat "${output}" --rootLayerFormat "${format}" \
        -textureFormat jpeg >"${log}" 2>&1; then
      echo "FAIL: ${format} root / ${output} output conversion failed"
      cat "${log}"
      exit 1
    fi
    if ! "${LUSDCAT}" --rewrite-layer "${converted}" -o "${WORK}/outputs/checked.usda" >"${log}" 2>&1; then
      echo "FAIL: cannot read ${format} root / ${output} output"
      cat "${log}"
      exit 1
    fi
    expected_texture='Texture.jpg'
    if [ "${output}" != usdz ]; then
      # Flat output retains external image bytes and must rebase the reference
      # to the original image when written into another directory.
      expected_texture='../Texture.png'
    fi
    if ! grep -Fq "@${expected_texture}@" "${WORK}/outputs/checked.usda"; then
      echo "FAIL: ${format} root / ${output} lost texture reference"
      exit 1
    fi
  done
done

cat >"${WORK}/instance-asset.usda" <<'USD'
#usda 1.0
def Xform "Asset" {
    def Xform "Child" {
        custom asset image = @Texture.png@
    }
}
USD
cat >"${WORK}/instances.usda" <<'USD'
#usda 1.0
(defaultPrim = "World")
def Xform "World" {
    def Xform "A" (
        references = @instance-asset.usda@</Asset>
        instanceable = true
    ) {}
    def Xform "B" (
        references = @instance-asset.usda@</Asset>
        instanceable = true
    ) {}
}
USD
for format in usda usdc; do
    output="${WORK}/outputs/instances-${format}.usdz"
    checked="${WORK}/outputs/instances-checked.usda"
    if ! "${LUSDZCONVERT}" "${WORK}/instances.usda" "${output}" --rootLayerFormat "${format}" ||
       ! "${LUSDCAT}" --rewrite-layer "${output}" -o "${checked}" ||
       [ "$(grep -c 'references = </Flattened_Prototype_' "${checked}")" -ne 2 ] ||
       ! grep -q 'def Xform "Child"' "${checked}" ||
       ! grep -Fq '@Texture.png@' "${checked}"; then
        echo "FAIL: ${format} package did not preserve both textured instances"
        exit 1
    fi
done

echo "PASS: lusdzconvert texture remap, directory input, output formats, and native instances"
