# SPIR-V compression experiments leading to ARXP v2

The investigation asked where ARX2 spends bytes and decode CPU on repeated instructions, both within one shader and across related shaders. Cross-module bulk copy-and-patch gave the largest combined improvement and became the basis of provisional ARXP v2. Single-module ARX2 and the locked v1 wire format remain compatible with existing streams.

## What we tried

| Experiment | Question | Outcome |
| --- | --- | --- |
| Separate field streams with general-purpose compression | Could moving semantic analysis to the encoder make standalone decode cheaper? | This explored a substantially different single-module format, closer to smol-v. We kept ARX2 as the standalone codec. |
| Reusable instruction sequences | Could one template represent a recurring sequence, including its internal SSA dependencies, with arguments for external IDs and changing literals? | Module-local templates saved 4.55% on the 1,078-module corpus in the best tested configuration. External ID bindings were the largest remaining cost. Sharing a dictionary across modules gave larger gains against separate ARX2 streams, but v1 pack copying already captured much of that repetition. |
| Bulk copy-and-patch | Could a decoder reconstruct a related shader by copying spans from earlier shaders, bypassing per-instruction tracker replay? | v2 copies spans, remaps IDs and applies sparse word patches. Unmatched spans share an ARX2 residual per block. On solid 0 A.D. and Wicked packs this cut size by 47% and 37% versus default v1 and sped up single-core decode by 6.5× and 5.2× versus v1 FAST_DECODE. Solid Xenia grew 31%. The default encoder tries both formats and chooses the smaller complete pack. [Design and benchmarks](bulk-pack.md) |
| Templates on the v2 residual | After fixing the production copy plan, how much repetition could a shared instruction dictionary still exploit? | Across four packs, two ID layouts and two parallelism settings, dictionaries saved 0.15–3.63% of complete v2 bytes. Median decode time rose in all 24 timing comparisons. We kept the ARX2 residual. [Experiment and measurements](bulk-residual-templates.md) |
| SPIR-V ID normalization | Would compact IDs or IDs aligned across related shaders improve compression before encoding? | The effect depends on the pack. With solid v2, alignment shrank Xenia from 59,078 to 35,785 bytes and increased Wicked from 483,185 to 512,715 bytes. Normalization remains an experimental opt-in preprocessing step. [Original and aligned measurements](bulk-residual-templates.md) |

## What round-trips

Both pack formats reproduce every input member byte for byte. The normalization experiment changes the input to the codec. Its checker independently parses operand roles, verifies a bijection on IDs and preservation of non-ID operands, then applies the inverse map and restores the original header bound to recover the source bytes. Unsupported inputs pass through. Published normalized pack sizes omit the inverse map, so those packs decode to the normalized modules.

The integration branch supports automatic selection and explicit version selection. v1 is locked. v2 awaits format and API review before freeze. [Wire format](../format-arxp.md)

## Next steps

A follow-up measured where v2 spends bytes and decode time, and tested further ideas with oracles. It found a stage-1 publish mismatch that silently corrupts output on a layout the spec allows, and an encoder-only layout that shrinks parallel packs. [Measurements and plan](pack-algorithm-next-steps.md)
