#!/bin/sh
# run_blender_cross.sh LUSDCAT GLTF_DIR WORK_DIR: blender_usd_cross.py with the
# Blender 5.x in $LIGHTUSD_BLENDER; exit 77 (skip) without a working one.
B=${LIGHTUSD_BLENDER:-}
if [ -z "$B" ] || [ ! -x "$B" ] || ! "$B" --version >/dev/null 2>&1; then
  echo "skip: set LIGHTUSD_BLENDER to a Blender 5.x executable"
  exit 77
fi
exec "$B" -b --factory-startup --python "$(dirname "$0")/blender_usd_cross.py" -- "$@"
