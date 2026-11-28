# Python runtime verification

Status: **resolved** — the full CPython extension pytest suite now runs and
passes in this environment without a pre-existing venv.

```sh
scripts/run-python-pytest.sh
# 544 passed, 37 skipped, 1 warning in ~8s
```

The script:

1. picks `python3.12` (or `PYTHON=`),
2. installs pytest with `pip --target build_ninja/pytest-libs` when it is not
   already importable,
3. builds `lightusd/_core` from `src/python/py-*.c` against
   `liblightusd_c.so` (via `scripts/test-python-ext-smoke.sh`),
4. assembles an importable package in `build_ninja/pytest-run/pkg`,
5. adds a `python3` PATH shim so tests that spawn subprocesses use the same
   interpreter/package,
6. runs `python3 -m pytest python/tests -q`.

The 37 skips are environment-gated (GPU/device-specific cases, optional
toolchains, assets absent from the checkout); they are not failures.

## Earlier blocker (historical)

The previous attempt used `/usr/bin/python3` and the uv-managed
`python3.11`, neither of which could install packages:

- no `pip` module; `ensurepip` failed; `uv venv` failed with
  `No module named 'encodings'`;
- `pip install -e .` hit `externally-managed-environment`.

A uv-managed **Python 3.12** interpreter on this machine does have a working
`pip`, and `pip install --target` works there, which unblocked the suite.

## Other executable checks (still present)

```sh
# CPython extension build/import/convert/validate
scripts/test-python-ext-smoke.sh
# CPython extension runtime OK 1 {"valid": True, "issue_count": 0}

# ctypes C API validation
python/tests/test_c_api_validation_ctypes.py
# ctypes C-API validation runtime OK
```

Registered as CTest `core_python_ext_smoke` and
`core_test_render_validate_python_ctypes` (both run inside the normal
`ctest` suite).
