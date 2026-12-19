# Créditos

🌐 [English](CREDITS.md) · **Português (BR)**

Este port só existe por causa do trabalho abaixo. Obrigado a todos.

## Toolkit

- **[xboxrecomp](https://github.com/sp00nznet/xboxrecomp)** — sp00nznet e
  [colaboradores](https://github.com/sp00nznet/xboxrecomp/blob/master/CONTRIBUTORS.md).
  Ele fornece:
  - as ferramentas de XBE e o recompilador de x86 para C;
  - o kernel emulado e o executor de pushbuffer da NV2A;
  - as camadas de USB, entrada e áudio;
  - o modelo de projeto de onde o `game/` parte.

  O port compila sobre a v0.19.0 (`e71693b`) mais o
  [`patches/`](patches/). MIT.
- **[xemu](https://github.com/xemu-project/xemu)** — os fontes do MCPX APU e
  as definições de registradores da NV2A dentro do xboxrecomp vêm do xemu.
  São LGPL-2.1-or-later, e este repositório não os modifica. O código NV2A do
  xemu também foi a referência de comportamento para o skinning de função
  fixa implementado aqui (reescrito, não copiado).

## Renderizador

- **[JetSetRadioFuture-Unleashed](https://github.com/JuMatt/JetSetRadioFuture-Unleashed)**
  — o front-end NV2A (`game/src/nv2a_gl`) e o back end em Metal
  (`game/src/nv2a_metal`). Ele traduz os comandos do pushbuffer, os vertex
  programs e os register combiners em shaders, e decodifica as texturas. MIT;
  veja `game/src/nv2a_gl/LICENSE.jsrf`.
- **[SMAA](https://www.iryoku.com/smaa/)** — Jorge Jimenez, Jose I.
  Echevarria, Belen Masia, Fernando Navarro e Diego Gutierrez. MIT.

## Ajuda de outras recompilações

- **uc2-recomp** — a rotina dele que corrige os pushbuffers gravados do D3D
  mostrou o que os software methods 12, 13 e 14 fazem.
- As recompilações de Xbox original listadas em
  [recomplauncher.com](https://recomplauncher.com/all) foram estudadas em
  busca de técnicas de renderização e de Android. Veja
  [docs/ANDROID_NOTES.md](docs/ANDROID_NOTES.md).

## Ferramentas

- [Capstone](https://www.capstone-engine.org/) — o motor de desmontagem x86
  usado nas análises.
- [SDL2](https://www.libsdl.org/) — janela, áudio e controles.
- Metal da Apple, CMake.

## Jogo

*The Punisher* (2005) foi desenvolvido pela Volition e publicado pela THQ. O
personagem é marca da Marvel. Este repositório não contém código nem dados do
jogo: você compila o port a partir do seu próprio disco.
