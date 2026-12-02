# DXMT fork: D3D12 ray tracing, DLSS → MetalFX, frame generation, HDR

An experimental fork of [3Shain/dxmt](https://github.com/3Shain/dxmt), the Direct3D to Metal translation layer for
Wine on macOS. It works on the Direct3D 12 side:

- DXR ray tracing on Metal hardware ray tracing
- DLSS and DLAA through the MetalFX temporal upscaler
- DLSS frame generation through MetalFX frame interpolation
- HDR output

**Tested with:** mostly one game, Forza Horizon 6, on one Mac (Apple M5 Max, native arm64 Wine with FEX).

**Known issues:** ray traced reflections and indirect light still flicker in places, and frame generation shows
artifacts, most of all at a low base frame rate.

**Downloads:** [releases](https://github.com/TxCsOffc/dxmt/releases). A release can be older than this branch.

**Details:** [FORK-NOTES.md](FORK-NOTES.md) has the benchmarks, switches, build steps and the full list of changes.

This fork is written with a lot of help from an AI assistant (Claude). Upstream does not accept AI-written code, so
the work stays here. Please report problems in [this fork's issues](https://github.com/TxCsOffc/dxmt/issues), not to
the DXMT developer.

The original README follows.

---

# DXMT

A Metal-based translation layer for Direct3D 11 and 10 which allows running 3D applications on macOS using Wine.

For the current status of the project, please refer to the [project wiki](https://github.com/3Shain/dxmt/wiki).

The most recent development builds can be found [here](https://github.com/3Shain/dxmt/actions).


## Build

See [DEVELOPMENT.md](docs/DEVELOPMENT.md)
