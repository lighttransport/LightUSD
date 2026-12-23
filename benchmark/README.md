# Benchmarks

| Directory | What it measures | How to run |
|---|---|---|
| [`vs-openusd/`](vs-openusd/) | Large-scene compose/write against OpenUSD | see [`vs-openusd/README.md`](vs-openusd/README.md) |
| [`lusdrender/`](lusdrender/) | lusdrender VRAM-budget runs (`bench_vram.sh`, `vram_ballast.py`) | see the script headers |
| [`curves/`](curves/) | lusdrender hair and streamlines: error against work, with and without `-curveFilter` | `gen_scenes.py OUT`, then `bench.py LUSDRENDER OUT/hair.usda --camera Far` |

Results and methodology: [`doc/benchmarks.md`](../doc/benchmarks.md),
[`doc/large-scene-vs-openusd.md`](../doc/large-scene-vs-openusd.md).
