# Credits

*The Settlers III* (*Die Siedler III*) was developed by Blue Byte and is published by Ubisoft.
ReSettlered III contains no copyrighted game files or assets; every player supplies their own copy.

## Derived from ReSettlered IV

The x86-to-C static recompiler (`recomp/`), PE loader (`common/`), and Win32/DirectX/SDL3 runtime
(`runtime/`) are adapted from **ReSettlered IV** (`https://github.com/fthomys/ReSettlered4`),
licensed under **GPL-3.0-or-later**. The Personal Edition line of that runtime is
[borowicz/ReSettlered4-pe](https://github.com/borowicz/ReSettlered4-pe).

## Community Maps

The optional map installer (`tools/install_maps.py` / `make maps`) downloads community-created
*Settlers III* maps on demand from **Settlers United** (`https://github.com/settlers-united/s3-maps`).

## Third-party code

| Directory | Description | License |
|---|---|---|
| `third_party/capstone` | Capstone 5.0.9 (x86 disassembler) | BSD 3-clause / LLVM |
| `third_party/stb` | stb_truetype 1.28 (GDI font rasterizer) | Public domain / MIT |
| `third_party/liberation-fonts` | Liberation Sans (Arial-compatible metrics) | SIL Open Font License 1.1 |
