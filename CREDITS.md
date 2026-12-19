# Credits

🌐 **English** · [Português (BR)](CREDITS.pt-BR.md)

This port only exists because of the work below. Thank you all.

## Toolkit

- **[xboxrecomp](https://github.com/sp00nznet/xboxrecomp)** — sp00nznet and
  [contributors](https://github.com/sp00nznet/xboxrecomp/blob/master/CONTRIBUTORS.md).
  It provides:
  - the XBE tools and the x86-to-C recompiler;
  - the emulated kernel and the NV2A pushbuffer executor;
  - the USB, input and audio layers;
  - the project template that `game/` starts from.

  The port builds against v0.19.0 (`e71693b`) plus
  [`patches/`](patches/). MIT.
- **[xemu](https://github.com/xemu-project/xemu)** — the MCPX APU sources and
  the NV2A register definitions inside xboxrecomp come from xemu. They are
  LGPL-2.1-or-later and this repository leaves them unmodified. xemu's NV2A
  code was also the behavioural reference for the fixed-function skinning
  implemented here (re-implemented, not copied).

## Renderer

- **[JetSetRadioFuture-Unleashed](https://github.com/JuMatt/JetSetRadioFuture-Unleashed)**
  — the NV2A front-end (`game/src/nv2a_gl`) and the Metal back end
  (`game/src/nv2a_metal`). It translates pushbuffer methods, vertex programs
  and register combiners into shaders, and decodes textures. MIT; see
  `game/src/nv2a_gl/LICENSE.jsrf`.
- **[SMAA](https://www.iryoku.com/smaa/)** — Jorge Jimenez, Jose I.
  Echevarria, Belen Masia, Fernando Navarro and Diego Gutierrez. MIT.

## Help from other recompilations

- **uc2-recomp** — its D3D recorded-pushbuffer fixup routine showed what
  software methods 12, 13 and 14 do.
- The original-Xbox recompilations listed on
  [recomplauncher.com](https://recomplauncher.com/all) were surveyed for
  renderer and Android techniques. See [docs/ANDROID_NOTES.md](docs/ANDROID_NOTES.md).

## Tools

- [Capstone](https://www.capstone-engine.org/) — the x86 disassembly engine
  used by the analysis tools.
- [SDL2](https://www.libsdl.org/) — window, audio and controllers.
- Apple's Metal, CMake.

## Game

*The Punisher* (2005) was developed by Volition and published by THQ. The
character is a trademark of Marvel. This repository contains no game code or
data: you build the port from your own disc.
