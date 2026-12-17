# Sourced by tests that package .usdz archives with `zip -0 -q ARCHIVE FILE...`.
# When the zip tool is missing (Git bash on Windows), define a `zip` shell
# function for that one form, writing the same stored (uncompressed) archive
# with Python's zipfile. Nothing changes where zip is installed.
if ! command -v zip >/dev/null 2>&1 && command -v python3 >/dev/null 2>&1; then
  zip() {
    if [ "$#" -lt 4 ] || [ "$1" != -0 ] || [ "$2" != -q ]; then
      echo "zip fallback: only 'zip -0 -q ARCHIVE FILE...' is supported" >&2
      return 2
    fi
    shift 2
    local archive="$1"
    shift
    # Native Python needs a Windows path for an absolute MSYS path.
    command -v cygpath >/dev/null 2>&1 && archive="$(cygpath -m "$archive")"
    python3 - "$archive" "$@" <<'PY'
import sys
import zipfile

archive, files = sys.argv[1], sys.argv[2:]
with zipfile.ZipFile(archive, "w", zipfile.ZIP_STORED) as z:
    for name in files:
        z.write(name, name)
PY
  }
fi
