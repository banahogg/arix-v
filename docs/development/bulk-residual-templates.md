# Instruction templates after bulk copy-and-patch

Experiment on ARXP v2 baseline `fbaed1b`. Retain the current ARX2 residual representation for v2. Across four packs, original and aligned IDs, and two layouts (16 size comparisons), the experimental shared dictionary reduced complete v2 size by 0.15–3.63%. It increased median decode time in all 24 timing comparisons. With automatic v1/v2 selection, Xenia and Skia still select v1 in every case.

## Complete pack measurements

P1 is a solid pack. P16 uses the production two-stage layout with encoder parallelism 16. Both members of each pair use identical input files in identical order. Throughput is decimal MB/s of output on one pinned core. Latency is median wall time on 16 workers. Arrows run from current v2 to the experimental encoding.

| Pack | IDs | P1 bytes | P1 MB/s | P16 bytes | P16 ms (16 workers) |
|---|---|---:|---:|---:|---:|
| Xenia | Original | 59,078 → 58,501 | 202 → 196 | 114,494 → 113,047 | 1.69 → 1.79 |
| Xenia | Aligned | 35,785 → 35,209 | 274 → 251 | 66,814 → 64,713 | 1.37 → 1.44 |
| 0 A.D. | Original | 31,384 → 31,338 | 418 → 401 | 50,852 → 50,238 | 1.52 → 1.56 |
| 0 A.D. | Aligned | 29,112 → 29,065 | 466 → 458 | 49,315 → 48,514 | 1.55 → 1.66 |
| Wicked | Original | 483,185 → 467,131 | 357 → 300 | 639,247 → 616,070 | 15.57 → 18.14 |
| Wicked | Aligned | 512,715 → 496,895 | 340 → 288 | 691,789 → 675,910 | 18.55 → 19.83 |
| Skia | Original | 69,547 → 69,297 | 102 → 92 | 74,409 → 73,647 | 1.21 → 1.37 |
| Skia | Aligned | 77,322 → 77,084 | 105 → 96 | 82,041 → 81,190 | 1.85 → 1.99 |

On original Wicked P16 the residuals shrink by 26,947 bytes (221,801 → 194,854), with 3,763 dictionary bytes, eight envelope bytes, and a three-byte reduction in inner framing. The net 23,177-byte gain costs 2.58 ms on 16 workers. In original 0 A.D. P1 only 4,921 of 31,384 baseline bytes belong to the residual; after dictionary and framing the net saving is 46 bytes. On aligned Xenia P16 the candidate saves 2,101 bytes against v2, while frozen v1 is already 9,298 bytes smaller than the candidate.

## Experimental controls

- Capture the synthetic SPIR-V residual of each production bulk block after the planner finishes. Mine one read-only dictionary from just these streams. Test exact and parameterized literals, windows up to 32 instructions and up to 256 entries. Encode the original result IDs, changing bindings, calls, and residual instructions. Keep plain ARX2 for blocks where a tagged template stream is larger or equal. Select the smaller fully serialized pack from the two dictionaries, giving the experiment the benefit of offline selection.
- The experimental envelope consists of four magic/version bytes, a four-byte dictionary length, the range-coded dictionary, and a complete inner v2-derived pack. A one-byte discriminator marks each replaced residual. The inner pack encoder rewrites the real residual lengths, block lengths and header checksum. Standalone bases retain their ARX2 encoding.
- Each control pack must match the uninstrumented Release CLI byte-for-byte. Compare the residual words and original ARX2 residual bytes, block members, and entire range-coded copy/patch command stream (with residual length restored for comparison) on both passes. Independently compare serialized header order, partition, sizes and stored flags.
- Use the winning candidate's on-wire dictionary to decode through the two-stage API. Compare the full output of every module to its input on every timed run, outside the timer, including ID-normalized inputs against their normalized bytes. The aligned sets use the same family-based renumbering policy; the new Skia set passed independent grammar and inverse-map checks for all 352 modules.
- Ryzen 9 5950X, exclusive shared-machine performance lock, two warmups and eleven interleaved measured rounds per variant. CPU 2 for one worker, physical cores 0–15 for 16. Pools, caller outputs and scratch are preallocated for both variants. Elapsed time includes header inspection, scratch reset, dictionary parse/destruction, both decode stages and the barrier. Sizes include all on-wire bytes. Output verification, encoder work and disk I/O are outside decode time.

## Scope

This prices the existing ARX2-based template codec as a residual-only addition. It excludes dictionary reuse across separate pack loads, templates for standalone bases, and joint optimization that changes copy spans. The miner and decoder are research implementations. Small latency differences should be treated cautiously; the largest size win on Wicked also had a slowdown in all eleven paired 16-worker rounds. The experiment changes no production format or freeze status.
