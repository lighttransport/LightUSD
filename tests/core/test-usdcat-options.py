#!/usr/bin/env python3
"""Exercise format dispatch and benchmark modes through the real CLI."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    binary = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="next-usdcat-options-") as tmp:
        root = Path(tmp)
        source = root / "root.usda"
        source.write_text('#usda 1.0\n( subLayers = [@child.usda@] )\n'
                          'def Xform "Root" { float value = 2.5 }\n')
        (root / "child.usda").write_text('#usda 1.0\ndef Scope "Child" {}\n')

        def run(*args, ok=True):
            result = subprocess.run([binary, *map(str, args)], capture_output=True,
                                    env=dict(os.environ, LIGHTUSD_TIMING="1"))
            assert (result.returncode == 0) == ok, result.stderr.decode()
            return result

        crate = root / "binary.usda"
        run("--rewrite-layer", "--output-format", "usdc", "--write-threads", 1,
            "-o", crate, source)
        assert crate.read_bytes().startswith(b"PXR-USDC")
        renamed = root / "binary.usdc"
        crate.rename(renamed)
        crate = renamed
        run("-l", crate)
        second = root / "threaded.usdc"
        run("--rewrite-layer", "--output-format", "usdc", "--write-threads", 8,
            "-o", second, source)
        assert crate.read_bytes() == second.read_bytes()
        text = root / "text.usdc"
        run("--rewrite-layer", "--output-format", "usda", "-o", text, crate)
        assert b"@child.usda@" in text.read_bytes()
        run("-f", "--output-format", "usda", "-o", text, source)
        assert text.read_bytes().startswith(b"#usda")
        assert b"subLayers" not in text.read_bytes()
        assert b'"Child"' in text.read_bytes()
        result = run("--compose-only", "--parse-threads", 1, source)
        assert b"composed: 2 prims" in result.stdout
        assert b"load+compose=" in result.stderr and b"teardown=" in result.stderr
        run("-f", "--output-format", "usdc", "-o", os.devnull, source)
        run("--compose-only", "-o", text, source, ok=False)
        run("--rewrite-layer", "--output-format", "usdc", source, ok=False)
        run("--parse-threads", "nonsense", source, ok=False)
        run("-l", "--max-crate-elements", 1, crate, ok=False)
        run("-l", "--max-crate-elements", 1024, crate)
        # A refused array must name the option that raises the limit.
        big = root / "big.usda"
        big.write_text('#usda 1.0\ndef Scope "Big" { int[] a = [%s] }\n'
                       % ", ".join(str(i % 7) for i in range(200)))
        packed = root / "big.usdc"
        run("--rewrite-layer", "--output-format", "usdc", "-o", packed, big)
        refs = root / "refs.usda"
        refs.write_text('#usda 1.0\n'
                        'def "Big" (references = @big.usdc@</Big>) {}\n')
        hint = b"hint: raise --max-crate-elements (now 100)"
        result = run("-l", "--max-crate-elements", 100, packed, ok=False)
        assert b"exceeds max_array_elements" in result.stderr
        assert hint in result.stderr, result.stderr.decode()
        # Flattening must not drop a layer that exists but cannot be loaded.
        subs = root / "subs.usda"
        subs.write_text('#usda 1.0\n( subLayers = [@big.usdc@] )\n')
        payload = root / "payload.usda"
        payload.write_text('#usda 1.0\n'
                           'def "Big" (payload = @big.usdc@</Big>) {}\n')
        out = root / "out.usdc"
        low = ("--memory-profile", "low")
        usdc = ("--output-format", "usdc", "-o", out)
        modes = [("-f",), ("-f", *usdc), ("-f", *low, *usdc),
                 ("-f", *low, "--batch-prims", 1, *usdc), ("--compose-only",)]
        for scene in (refs, subs, payload):
            for mode in modes:
                args = (*mode, "--max-crate-elements", 100, scene)
                result = run(*args, ok=False)
                assert hint in result.stderr, result.stderr.decode()
                assert b"exists but could not be loaded" in result.stderr
                assert b"--allow-unloadable-layers" in result.stderr
                assert not out.exists(), mode
                result = run("--allow-unloadable-layers", *args)
                assert hint in result.stderr, result.stderr.decode()
                out.unlink(missing_ok=True)
                run(*mode, scene)
                out.unlink(missing_ok=True)
        # Text that does not parse counts too; a missing file does not, nor
        # does a broken layer that the composed scene never reaches.
        (root / "broken.usda").write_text("#usda 1.0\ndef {{{\n")
        for asset, ok in (("broken.usda", False), ("absent.usda", True)):
            scene = root / "asset.usda"
            scene.write_text('#usda 1.0\ndef "Big" (references = @%s@</Big>) {}\n'
                             % asset)
            run("-f", scene, ok=ok)
        unused = root / "unused.usda"
        unused.write_text("""#usda 1.0
def "Big" (
    variants = { string v = "a" }
    prepend variantSets = "v"
)
{
    variantSet "v" = {
        "a" { int kept = 1 }
        "b" (references = @broken.usda@</Big>) { }
    }
}
""")
        run("-f", unused)
        run("-f", "--defer-payloads", "--max-crate-elements", 100, payload)
        result = run("-l", "--max-crate-elements", 200, packed)
        assert b"hint:" not in result.stderr
        run("--max-crate-elements", "-1", source, ok=False)
        run("--max-crate-elements", "4294967296", source, ok=False)
        run("--max-memory-mib", "0", source, ok=False)
        run("-l", "--max-memory-mib", 16, source)
        run("--output-format", "invalid", source, ok=False)


if __name__ == "__main__":
    main()
