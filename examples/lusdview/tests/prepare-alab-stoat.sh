#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Prepare a single static baked frame outside the checkout. No dataset edits.
set -euo pipefail
merged="$(realpath "${1:?Provide the merged ALab directory}")"
archive="$(realpath "${2:?Provide the baked procedurals zip}")"
test -f "$merged/entity/stoat01/stoat01.usda"
out="$(mktemp -d "${TMPDIR:-/tmp}/stoat-review.XXXXXX")"
unzip -q "$archive" 'baked_procedurals/clip.topology.usd' \
  'baked_procedurals/stoat.usd' 'baked_procedurals/uvs.usd' \
  'baked_procedurals/materials.usda' 'baked_procedurals/textures/stoat*' \
  'baked_procedurals/payload/stoat_body_main.1004.usd' -d "$out"
cat >"$out/static.usda" <<EOF
#usda 1.0
(
    startTimeCode = 1004
    endTimeCode = 1004
    metersPerUnit = 0.01
    upAxis = "Y"
    subLayers = [@baked_procedurals/payload/stoat_body_main.1004.usd@, @baked_procedurals/clip.topology.usd@]
)
def Xform "root" {
    def Xform "stoat" (
        prepend payload = [
            @baked_procedurals/materials.usda@</root/stoat>,
            @baked_procedurals/stoat.usd@</root/stoat>,
            @baked_procedurals/uvs.usd@</root/stoat>
        ]
        prepend references = [
            @$merged/fragment/geocache/animbase/stoat/mk020_0281_geocache_animbase_stoat.usda@,
            @$merged/entity/stoat01/stoat01.usda@
        ]
    ) {
        over "body_M_hrc" (
            variants = { string alfro = "render" }
        ) {}
    }
}
EOF
printf '%s\n' "$out/static.usda"
