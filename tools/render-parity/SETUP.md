# render-parity setup

The driver (`render_parity.py`) and the lusdview test notes are generic. Keep
everything specific to your machines out of the repository:

- **Node config** (hosts, repo/build paths, Blender, GPU limits): copy
  `nodes.example.json` and edit it. Lookup order:
  1. `$RENDER_PARITY_NODES`
  2. `<repo>/.local/render-parity/nodes.json`
  3. `~/.config/render-parity/nodes.json`
- **Scratch directory**: `$RENDER_PARITY_SCRATCH`, default
  `<tmpdir>/render-parity`. Point it at a disk with room for EXRs that should
  survive a reboot.
- **Local notes** (host names and addresses, disk layout, GPU-sharing masks,
  reference-image locations, remote build commands): put them in
  `<repo>/.local/render-parity/NOTES.md`.

`.local/` is listed in `.gitignore`, so none of this is committed. Docs in the
repo refer to hosts by role only (for example "the Windows test host", "the
NVIDIA Linux host"); the mapping to real machines lives in `.local/`.
