# The Punisher — recompilação estática para macOS (Android em seguida)

🌐 [English](README.md) · **Português (BR)**

Port nativo de **The Punisher** (Xbox original, 2005, THQ/Volition, EUA,
Title ID `54510018`, XDK 5849) para **macOS/arm64**, feito por recompilação
estática. O código x86 do jogo é traduzido para C e compilado num executável
nativo, e os gráficos rodam em Metal. Não é um emulador. O próximo alvo é
Android/arm64 com Vulkan, usando o mesmo núcleo.

**A primeira missão é jogável.** O jogo:

- inicia e toca os vídeos de abertura;
- mostra os menus e deixa criar um perfil;
- roda a cutscene do interrogatório, feita no motor do jogo;
- coloca você na primeira fase (o beco do crack-house em Nova York), com o
  personagem em terceira pessoa, inimigos, HUD, áudio e controle funcionando.

Roda a 60 fps estáveis a 1080p num M4 Pro.

> **Nenhum dado do jogo está incluído.** Você precisa da sua própria cópia,
> como imagem XISO do disco original. O build extrai o executável dessa
> imagem, e o jogo lê os dados direto dela enquanto roda.

## Situação

| Parte | Estado |
|---|---|
| Boot, vídeos, menus, perfis | ✅ |
| Cutscenes no motor do jogo | ✅ os personagens aparecem (skinning de função fixa) |
| Primeira fase: andar, câmera, atirar, HUD | ✅ |
| Áudio (música, efeitos, vozes) | ✅ limpo nos menus e no gameplay. Alguns momentos altos do vídeo de abertura estouram rapidinho |
| Teclado | ✅ funciona como controle por padrão |
| Controles (Xbox, PlayStation, Switch Pro, 8BitDo, MFi) | ⚠️ suportados via SDL2, mas ainda não testados com controle de verdade |
| Estabilidade | ⚠️ um travamento intermitente alguns segundos depois de entrar na primeira fase apareceu uma vez em três partidas a 1080p; correção em andamento |
| Fases seguintes | ❓ ainda não jogadas |
| Android (Vulkan) | 🚧 próximo passo. A pesquisa está em [docs/ANDROID_NOTES.md](docs/ANDROID_NOTES.md) |

Opções gráficas:

- resolução interna de 480p até 4K;
- MSAA (4x por padrão);
- SMAA opcional;
- filtro anisotrópico 16x.

## Requisitos

- Mac com Apple silicon.
- Xcode Command Line Tools.
- CMake 3.20 ou mais novo.
- `sdl2` e `openssl@3` do Homebrew.
- Python 3.12. O `scripts/rebuild.sh` cria a `.venv` e instala o `capstone`
  nela.
- Uns 3 GB livres para o C gerado e o build.

## Como compilar

```sh
ISO="/caminho/para/Punisher, The (USA).iso" scripts/rebuild.sh
```

O `scripts/rebuild.sh` roda as etapas abaixo, nesta ordem. Dá para rodar
qualquer uma sozinha pelo nome, por exemplo `scripts/rebuild.sh lift build`.

| Etapa | O que faz |
|---|---|
| `toolkit` | O [`scripts/setup_toolkit.sh`](scripts/setup_toolkit.sh) clona o [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) v0.19.0 em `third_party/xboxrecomp` e aplica o [`patches/xboxrecomp-v0.19.0-punisher.patch`](patches/). Com `TOOLKIT_FORK=1`, clona no lugar dele o fork [erikomis/xboxrecomp](https://github.com/erikomis/xboxrecomp) (branch `punisher`), que tem as mesmas mudanças em forma de commits. |
| `venv` | Cria o virtualenv Python 3.12 com o capstone. |
| `extract` | O [`scripts/extract_xbe.py`](scripts/extract_xbe.py) copia o `default.xbe` e a lista de arquivos do disco para `game_files/`. |
| `analyse` | Roda as análises do toolkit: leitor de XBE, desmontagem, identificação de funções e análise de ABI. |
| `lift` | Traduz o x86 para C em `game/src/recomp/gen/`: umas 11 mil funções, 250 por arquivo. |
| `build` | Roda o CMake e gera `game/build/punisher_recomp`. |

## Como jogar

```sh
PUNISHER_ISO="/caminho/para/Punisher, The (USA).iso" scripts/run_mac.sh
```

**Teclado.** Ao conectar um controle, ele assume, e o teclado continua
funcionando junto.

| Ação | Tecla |
|---|---|
| Andar (analógico esquerdo) | W A S D |
| Olhar / mirar (analógico direito) | I J K L |
| A / B / X / Y | Z / X / C / V |
| Gatilho esquerdo / direito (o direito atira) | 1 / 3 |
| Black / White | E / Q |
| Start / Back | Enter / Backspace |
| Direcional | setas |

No controle, os botões seguem a posição: o X do PlayStation é o A. Black e
White ficam em LB e RB. No DualShock 4 e no DualSense, a barra de luz fica
vermelha.

**Configurações** (variáveis de ambiente):

| Variável | Padrão | Significado |
|---|---|---|
| `PUNISHER_RES` | `1080p` | Resolução interna: `480p`, `720p`, `1080p`, `1440p`, `4k` ou um multiplicador como `x3`. O jogo desenha 640×480, e a GPU renderiza num múltiplo inteiro disso. |
| `PUNISHER_MSAA` | `4` | Amostras de MSAA: 1, 2, 4 ou 8. |
| `PUNISHER_SMAA` | `0` | `1` liga o SMAA. |
| `RECOMP_GL_ANISO` | `16` | Nível do filtro anisotrópico. |
| `PUNISHER_WINDOW_SCALE` | | Tamanho da janela, em múltiplos de 640×480. |
| `PUNISHER_CONTROLLER_DB` | | Mapeamentos extras de controle para o SDL (formato gamecontrollerdb.txt). |
| `PUNISHER_ISO` | | A imagem do disco. Os arquivos são lidos dela, sem extrair. |
| `PUNISHER_GAME_DIR` | `game_files` | Pasta com o `default.xbe`. Arquivos colocados nela têm prioridade sobre os do disco. |
| `PUNISHER_HDD_DIR` | a do toolkit | Onde ficam os saves. |

## Como funciona

O jogo tem o Direct3D 8 linkado estaticamente (D3D8LTCG), então nunca chama
uma API de D3D que dê para substituir. Em vez disso, ele mesmo escreve os
buffers de comando da GPU NV2A (pushbuffers). O toolkit roda o código
traduzido sobre um kernel de Xbox emulado. O executor de pushbuffer dele
percorre esses buffers e entrega cada comando de vídeo ao renderizador.

O renderizador tem duas metades:

- o front-end NV2A do [Jet Set Radio Future Unleashed](https://github.com/JuMatt/JetSetRadioFuture-Unleashed)
  (`game/src/nv2a_gl`), que traduz vertex programs, register combiners,
  texturas e superfícies em shaders e estado;
- um back end em Metal (`game/src/nv2a_metal`).

O áudio é o MCPX APU emulado do toolkit, tocado pelo SDL2.

### O que foi preciso para ficar jogável

Cada item é uma diferença real entre este jogo e o que o toolkit supunha. Os
detalhes estão em comentários no próprio código.

- **Reaproveitar memória contígua** (`RECOMP_HEAP_RECLAIM=1`,
  `game/src/main.c`). O toolkit guardava para sempre cada bloco liberado. A
  janela de 64 MB acabava ao carregar a missão, os framebuffers de 2,4 MB da
  fase eram recusados e o D3D desenhava no endereço físico 0. Resultado: tela
  preta.
- **Vertex blending de função fixa** (`game/src/nv2a_gl/nv2a_vsh.c`,
  `nv2a_gl.c`). Todo personagem deste jogo é desenhado com o skinning por
  hardware do D3D: até quatro matrizes model-view misturadas por pesos em
  cada vértice. O front-end só guardava a matriz 0, então os personagens
  iam parar na câmera. O jogador sumia, e os close-ups viravam faixas
  atravessando a tela.
- **Pushbuffers gravados** (`nv2a_pb_software_method` no `main.c`). O D3D
  reaproveita buffers de comando pré-gravados e corrige o JUMP final deles
  pelo handler de interrupção da GPU (software methods 12, 13 e 14). Sem
  essa correção, o walker repetia comandos velhos e o frame da fase nunca
  chegava na tela.
- **Fences sem kick** (o watchdog de kick no `main.c`). O D3D insere algumas
  fences sem mandar a GPU andar. No console, outra coisa faz isso logo
  depois; aqui o jogo esperava para sempre ao começar a missão.
- **Evento de ocupado do D3D** (software method 5, mais
  `xbox_KeSetGuestEvent` no toolkit). Acorda o D3D quando ele dorme esperando
  a GPU.
- **DMA walk por padrão** (`RECOMP_PB_WALK=dma`). O segment scan parava no
  primeiro jump para fora do anel e perdia as fences depois dele.
- **Latch da fence no segment scan, e o semáforo achado pelo device do D3D**
  (patch do toolkit, `nv2a_pb_exec.c`).
- **Memória contígua fora das páginas físicas da imagem**
  (`RECOMP_CONTIG_AVOID_IMAGE=1`). O DirectSound aponta vozes para dentro do
  `.data` de 14 MB da imagem. Um framebuffer no mesmo endereço físico fazia o
  APU tocar o framebuffer: ruído no volume máximo em todos os vídeos.
- **Arquivos do disco direto da ISO** (toolkit, `xiso_vfs.c`). Não precisa
  extrair.
- **Correções no renderizador para este jogo.** Ganchos nos caminhos rápidos
  do executor, texturas paletizadas de 8 bits, a matriz composta espelhada
  nas constantes 0–3, o retângulo de clip usado como scissor e a escolha de
  qual superfície mostrar.

### Chaves de depuração

Úteis quando algo parece errado:

| Variável | O que faz |
|---|---|
| `RECOMP_GL_DUMP_FB=<prefixo>` | Salva frames em BMP. Use com `RECOMP_GL_DUMP_SECS`, `_EVERY` e `_MAX`. |
| `RECOMP_GL_DRAW_LOG=<n>` | Uma linha por draw num frame com pelo menos n draws. Use com `RECOMP_GL_DRAW_LOG_SEC`. |
| `RECOMP_GL_FF_NOSKIN=1` | Desliga o skinning de função fixa, para comparar. |
| `RECOMP_GL_PRESENT_LOG=1` | Mostra qual superfície está sendo exibida. |
| `RECOMP_PAD_LIVE=<arquivo>` | Controla o pad por um arquivo: acrescente nomes de botão como `a`, `start` ou `lup:1000` enquanto o jogo roda. |
| `RECOMP_AUDIO_WAV=<arquivo>` | Grava a saída de áudio. |
| `RECOMP_MUTE=1` | Silencia a saída de som. |

## Estrutura do repositório

| Caminho | Conteúdo |
|---|---|
| [`game/`](game/) | O port: `main.c` (boot, ambiente, ganchos do D3D), o renderizador (`src/nv2a_gl`, `src/nv2a_metal`), a janela e os controles do Mac, e o `CMakeLists.txt` |
| [`patches/`](patches/) | O patch do toolkit sobre o xboxrecomp v0.19.0 |
| [`scripts/`](scripts/) | `rebuild.sh`, `setup_toolkit.sh`, `extract_xbe.py`, `run_mac.sh` |
| [`docs/`](docs/) | Anotações, incluindo a pesquisa do Android |

## Créditos e licença

Veja [CREDITS.pt-BR.md](CREDITS.pt-BR.md). O projeto usa a licença MIT; veja
[LICENSE](LICENSE). *The Punisher* é marca da Marvel, e o jogo pertence às
suas publicadoras. Este projeto não contém nenhum código ou arquivo deles.
