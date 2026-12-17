# Sourced by tests that render with lusdview's OpenGL backend.
#
# OpenGL needs a window system: an Xvfb server on Linux (xvfb-run), an X or
# Wayland display, or the desktop session on Windows. Sets:
#   GL_RUN_OK=1 and GL_RUN=(prefix...)  -- run the GL viewer as "${GL_RUN[@]}" "$BIN" ...
#   GL_RUN_OK=0                          -- no way to run OpenGL here; skip
#   GL_RUN_DESC                          -- how it runs, for messages
GL_RUN=()
GL_RUN_OK=1
if command -v xvfb-run >/dev/null 2>&1; then
  GL_RUN=(xvfb-run -a)
  GL_RUN_DESC="xvfb-run"
elif [ "${OS:-}" = Windows_NT ]; then
  GL_RUN_DESC="Windows desktop"
elif [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]; then
  GL_RUN_DESC="display ${DISPLAY:-${WAYLAND_DISPLAY:-}}"
else
  GL_RUN_OK=0
  GL_RUN_DESC="none (no xvfb-run, no display)"
fi
