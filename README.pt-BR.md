# The Punisher — recompilação estática (macOS, Android, Windows)

<a href="https://recomplauncher.com/game/punisher-recomp"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

🌐 [English](README.md) · **Português (BR)**

Port nativo de **The Punisher** (Xbox original, 2005, THQ/Volition, EUA,
Title ID `54510018`, XDK 5849) para **macOS/arm64**, feito por recompilação
estática. O código x86 do jogo é traduzido para C e compilado num executável
nativo. Não é um emulador. Os gráficos rodam em Metal no macOS e em Vulkan no
Android/arm64 e no Windows/x64, todos com o mesmo front-end NV2A.

**A primeira missão é jogável.** O jogo:

- inicia e toca os vídeos de abertura;
- mostra os menus e deixa criar um perfil;
- roda a cutscene do interrogatório, feita no motor do jogo;
- coloca você na primeira fase (o beco do crack-house em Nova York), com o
  personagem em terceira pessoa, inimigos, HUD, áudio e controle funcionando.

Roda a 60 fps estáveis a 1080p num M4 Pro, e a 60 fps no gameplay num
tablet Android. Os textos vêm em português do Brasil por padrão, montados a
partir do seu próprio disco; o inglês continua a uma chave de distância.

O que já foi feito e o que vem a seguir está no [ROADMAP.pt-BR.md](ROADMAP.pt-BR.md).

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
| Mouse e teclado (Mac, Windows) | ✅ mira com o mouse (gira a câmera diretamente), teclas da versão de PC, avisos com as teclas, ligados por padrão, junto com um controle |
| Controles (Xbox, PlayStation, Switch Pro, 8BitDo, MFi) | ⚠️ suportados via SDL2, mas ainda não testados com controle de verdade |
| Estabilidade | ✅ o travamento do Start/vibração foi corrigido (a resposta do USB corria junto com o jogo; a trava DISPATCH do toolkit está ligada). Seis testes longos no Mac, 3×400 s pausando sem parar e 3×11 min jogando, todos limpos |
| Fases seguintes | ❓ ainda não jogadas |
| Android (Vulkan) | 🚧 já joga: **60 fps travados no gameplay**, inclusive no frame mais pesado da primeira fase (6.459 draws), em classe 720p (1280×960) com MSAA 4x e controles na tela. As cutscenes no motor do jogo rodam entre 45 e 57 fps e o tablet esquenta até uns 80 °C; as duas coisas estão em andamento. Por enquanto só compilado aqui: o APK montado a partir do seu disco vem a seguir |
| Windows (Vulkan) | ✅ já joga: título, perfis, menu do apartamento, missão War Zone (carregamento, cutscenes e gameplay da primeira fase, incluindo andar) verificados a 720p com teclado. 58–60 fps nos menus e cutscenes; os primeiros segundos de uma missão oscilam (40–55 fps) enquanto shaders e texturas são compilados/carregados e depois voltam a 60. Build MinGW-w64, o mesmo back-end Vulkan do Android; os arquivos do disco precisam ser extraídos (o VFS de ISO do toolkit é só POSIX). Veja [docs/WINDOWS_NOTES.md](docs/WINDOWS_NOTES.md) |

| Português do Brasil | ✅ menus, as sete tabelas de texto (1.356 textos) e 2.183 legendas e tutoriais em 97 arquivos de fase. Remontado a partir do seu disco por [`scripts/build_ptbr_mod.py`](scripts/build_ptbr_mod.py); `PUNISHER_LANG=en` joga no inglês original. No RecompLauncher é a configuração Idioma (inglês por padrão) |
| Instalador (macOS, Windows) | ✅ dois cliques em `Instalar The Punisher (Mac).command` ou `Instalar The Punisher (Windows).bat`: escolha a ISO, o idioma, a resolução, o MSAA e o widescreen; ele compila o jogo e cria um atalho na Mesa |
| Releases | v0.1.0 para macOS (2026-12-19). Android e Windows ainda não |

Opções gráficas:

- resolução interna de 480p até 4K;
- MSAA (4x por padrão);
- SMAA opcional;
- filtro anisotrópico 16x.

## Jogar pelo RecompLauncher

O [RecompLauncher](https://recomplauncher.com/game/punisher-recomp) instala o
port, compila a partir do seu próprio disco e abre o jogo:

1. Instale The Punisher pelo RecompLauncher.
2. Escolha sua imagem de disco (`.iso`: XISO ou dump completo do disco
   americano) ou uma pasta com os arquivos do disco. O launcher confere a
   cópia e, se for a XISO americana conhecida, mostra que ela é verificada.
3. A instalação compila o jogo no seu computador, uma vez só: de 10 a 30
   minutos e uns 4 GB. No Mac, o macOS pode pedir para instalar as Command
   Line Tools da Apple; CMake, SDL2, OpenSSL e Python 3.12 são instalados pelo
   Homebrew. No Windows o compilador, o CMake, o SDL2, o Vulkan e o Python vêm
   do MSYS2: na primeira vez a instalação baixa uma cópia própria em
   `C:\punisher-recomp-tools` (uns 1,5 GB; um MSYS2 que você já tenha nunca é
   alterado) e copia os arquivos do disco para junto do jogo (uns 3 GB).
4. Aperte Jogar. Idioma (inglês ou português do Brasil), resolução, janela,
   V-Sync, MSAA, SMAA, filtro de texturas e som ficam na aba de configurações
   do jogo. O português é montado a partir do seu disco na primeira vez que
   você joga com ele, em poucos segundos, em `cache/pt-br` na pasta de dados. Os saves ganham backup depois
   de cada sessão, e os mods do [GameBanana](https://gamebanana.com/games/14461)
   se instalam pela aba Mods.

O launcher só executa o [`punisher.sh`](punisher.sh) no Mac e o
[`punisher.cmd`](punisher.cmd) no Windows, do jeito descrito no
[`recomplauncher.json`](recomplauncher.json). O `punisher.cmd` encontra ou
instala o MSYS2 ([`scripts/windows/punisher.ps1`](scripts/windows/punisher.ps1))
e roda nele o mesmo `punisher.sh`. Na mão funciona igual:

```sh
./punisher.sh --prepare --game "/caminho/para/Punisher, The (USA).iso"   # compila uma vez
./punisher.sh --play    --game "/caminho/para/Punisher, The (USA).iso"   # joga
```

```bat
punisher.cmd --prepare --game "D:\Jogos\Punisher, The (USA).iso"
punisher.cmd --play    --game "D:\Jogos\Punisher, The (USA).iso"
```

O `--prepare` confere o disco (imagem de Xbox original, Title ID
`54510018`) e roda os passos do `scripts/rebuild.sh` descritos abaixo. Se o
jogo já foi compilado com os mesmos fontes e o mesmo `default.xbe`, ele para
na hora.

O `--play` guarda tudo o que o jogo grava numa pasta de dados só: a do
launcher (`RECOMPLAUNCHER_DATA`) ou, na mão, `~/Library/Application
Support/punisher-recomp` (`%APPDATA%\punisher-recomp` no Windows).

| Na pasta de dados | O que é |
|---|---|
| `settings.ini` | As opções, um `chave=valor` por linha: `resolution` (`480p` … `4k`), `fullscreen` (0/1), `window_scale` (1–4), `vsync`, `msaa` (1/2/4/8), `smaa`, `aniso` (1–16), `widescreen` (0: 4:3, 1: 16:9), `mute`. Uma variável de ambiente da tabela em "Como jogar" vale mais que o arquivo. |
| `hdd/` | O HD do Xbox: os saves ficam em `hdd/UDATA` (`PUNISHER_HDD_DIR`). |
| `mods/` | Uma pasta por mod, com os arquivos na mesma estrutura do disco (`mods/<mod>/data/movies/intro.bik` substitui o `data/movies/intro.bik` do disco). Se dois mods trazem o mesmo arquivo, vence a pasta cujo nome vem por último em ordem alfabética. Uma pasta que começa com `_` fica desligada. |
| `cache/` | O cache de shaders e a pasta disco-mais-mods que o jogo lê. |
| `logs/` | `game.log` (a última sessão), `game.1.log` e `setup.log`. |

O `scripts/package-recomplauncher.sh <versão>` gera os zips da release,
`out/punisher-recomp-<versão>-macos-arm64.zip` e
`out/punisher-recomp-<versão>-windows-x64.zip`, com o `recomplauncher.json`
e o programa do sistema no topo e nenhum dado do jogo.

## Requisitos

- Mac com Apple silicon.
- Xcode Command Line Tools.
- CMake 3.20 ou mais novo.
- `sdl2` e `openssl@3` do Homebrew.
- Python 3.12. O `scripts/rebuild.sh` cria a `.venv` e instala o `capstone`
  nela.
- Uns 3 GB livres para o C gerado e o build.

Windows (shell **MINGW64** do MSYS2), usando Vulkan:

- Pacotes do MSYS2 instalados por `scripts/windows/setup_deps.sh`: GCC
  MinGW-w64, CMake, Ninja, `SDL2`, `glslang` e `vulkan-devel`.
- GPU e driver com Vulkan 1.3.
- Python 3.12 no `PATH`; o venv fica em `.venv\Scripts`.
- O disco extraído em `game_files\` (veja a nota em
  [docs/WINDOWS_NOTES.md](docs/WINDOWS_NOTES.md)).

## Como compilar

```sh
ISO="/caminho/para/Punisher, The (USA).iso" scripts/rebuild.sh
```

No Windows, pelo shell MINGW64 do MSYS2, depois de `scripts/windows/setup_deps.sh`:

```sh
ISO="E:/games/Punisher, The (USA).iso" scripts/rebuild.sh
# -> game/build/punisher_recomp.exe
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

No Windows, pelo mesmo shell MSYS2: `scripts/run_windows.sh`. Configurações,
saves, logs e cache de shaders ficam em `%APPDATA%\punisher-recomp`; veja
[docs/WINDOWS_NOTES.md](docs/WINDOWS_NOTES.md).

**Mouse e teclado** (Mac e Windows). O mouse mira assim que a janela do
jogo tem o foco, e o ponteiro fica escondido, em janela ou em tela cheia.
Ele gira a câmera diretamente, sempre o mesmo ângulo para o mesmo
movimento, seja qual for a velocidade, dentro dos limites de cima e de
baixo do próprio jogo; na mira fina a imagem aproxima e o mouse gira menos
junto, então move a imagem o mesmo tanto de antes. Trocar de app (Cmd-Tab,
Alt-Tab) ou minimizar devolve o ponteiro; ao voltar, o jogo pega de novo.
Um controle continua funcionando junto, e mexer o mouse num menu não faz
nada. Os avisos de botão seguem o último aparelho usado: com teclado e
mouse o jogo mostra as teclas (`[E]`, `SPC`, `LMB` ...) onde mostraria A,
B ou X, e volta aos botões do Xbox assim que você mexe num controle. As
teclas valem pela posição: num teclado AZERTY, W A S D é Z Q S D (os
avisos dão o nome das teclas do seu layout).

O layout segue o padrão da própria versão de PC (2005) onde o jogo de Xbox
tem a ação:

| Ação | Tecla | Controle Xbox |
|---|---|---|
| Andar | W A S D | analógico esquerdo |
| Olhar / mirar | mouse | analógico direito |
| Atirar | botão esquerdo do mouse ou Ctrl esquerdo | gatilho direito |
| Tiro alternativo / arremessar | botão direito do mouse ou Z | gatilho esquerdo |
| Esquivar | Espaço | B |
| Agarrar, usar, recarregar | E ou R | A |
| Execução rápida, interrogar | Q | X |
| Modo Carnificina, soltar, ajuda | Tab (também N, F1) | Y |
| Trocar armas, pegar arma | G ou X | Black / White |
| Agachar | C | clique do analógico esquerdo |
| Mira precisa | F ou botão do meio do mouse | clique do analógico direito |
| Pistola / próxima arma | 1 / 3, roda para cima / baixo, setas | direcional cima / baixo |
| Fuzil | 2 ou 4, setas | direcional esquerda / direita |
| Pausar | Esc ou Enter | Start |
| Voltar | Backspace | Back |

Nos menus o botão esquerdo do mouse escolhe (A) e o direito ou o Esc volta
(B); setas, E, Espaço e Enter também funcionam. O que cada tecla faz é
decidido quando você aperta, então o Esc que abre o menu de pausa não o
fecha junto. Interrogatórios e o guindaste usam o analógico para cima e
para baixo: W e S.

`PUNISHER_KEYS=pad` volta o teclado a ser um controle no estilo dos
emuladores (o mouse continua mirando): W A S D analógico esquerdo, I J K L
analógico direito, Z X C V = A B X Y, 1 / 3 gatilho esquerdo / direito,
E / Q Black / White, Enter / Backspace Start / Back, setas direcional,
Shift / Ctrl cliques dos analógicos.

No controle, os botões seguem a posição: o X do PlayStation é o A. Black e
White ficam em LB e RB. No DualShock 4 e no DualSense, a barra de luz fica
vermelha.

**Sair do jogo.** Segure **Start + Back** por dois segundos: no controle, no
teclado (Enter + Backspace) ou nos botões de toque do Android. Funciona no
macOS, no Windows e no Android, inclusive em tela cheia. Os jeitos do próprio
sistema continuam valendo: fechar a janela, Cmd+Q no Mac, Alt+F4 no Windows.
No Android o jogo também sai da lista de apps recentes.

**Configurações** (variáveis de ambiente):

| Variável | Padrão | Significado |
|---|---|---|
| `PUNISHER_RES` | `1080p` | Resolução interna: `480p`, `720p`, `1080p`, `1440p`, `4k` ou um multiplicador como `x3`. O jogo desenha 640×480, e a GPU renderiza num múltiplo inteiro disso. |
| `PUNISHER_MSAA` | `4` | Amostras de MSAA: 1, 2, 4 ou 8. |
| `PUNISHER_SMAA` | `0` | `1` liga o SMAA. |
| `PUNISHER_LANG` | `pt-br` | `pt-br` joga com a tradução para português do Brasil (montada a partir do disco na primeira vez), `en` no inglês original. |
| `PUNISHER_WIDESCREEN` | `0` | `1` alarga a imagem para 16:9, sem as barras pretas nas laterais: a câmera abre e mostra mais dos lados, e o HUD vai para as bordas; menus e legendas continuam no centro (`PUNISHER_WIDE_CAMERA=0` e `PUNISHER_WIDE_HUD=0` desligam essas duas coisas). |
| `PUNISHER_MOUSE` | `1` | `0` desliga a mira com o mouse (Mac e Windows). |
| `PUNISHER_MOUSE_SENS` | `1` | Sensibilidade do mouse, de 0.01 a 20: em 1, cada contagem gira a câmera 0,05°, ou 360° em uns 23 cm a 800 dpi. |
| `PUNISHER_MOUSE_INVERT` | `0` | `1`: empurrar o mouse para a frente olha para baixo. |
| `PUNISHER_MOUSE_SENS_Y` | `1` | Sensibilidade vertical, um múltiplo de `PUNISHER_MOUSE_SENS`. |
| `PUNISHER_MOUSE_ZOOM_SENS` | `1` | Mira precisa: `1` move a imagem o mesmo tanto que sem zoom; `0.5` metade. |
| `PUNISHER_KEYS` | `pc` | `pc` é o layout acima; `pad`, o teclado como controle no estilo dos emuladores. |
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
| `PUNISHER_MOUSE_TEST=<roteiro>` | Mouse e teclas sintéticos numa linha do tempo (`<ms>:m=dx,dy`, `b=l+`, `w=1`, `k=Space+`, `pad=<hex>`, `waitplay`, `log=<ms>` ...; veja `game/src/host_mouse.c`), para testes. Com ele, o mouse de verdade nunca é capturado. |
| `RECOMP_PAD_LIVE=<arquivo>` | Controla o pad por um arquivo: acrescente nomes de botão como `a`, `start` ou `lup:1000` enquanto o jogo roda. |
| `RECOMP_AUDIO_WAV=<arquivo>` | Grava a saída de áudio. |
| `RECOMP_MUTE=1` | Silencia a saída de som. |

## Estrutura do repositório

| Caminho | Conteúdo |
|---|---|
| [`game/`](game/) | O port: `main.c` (boot, ambiente, ganchos do D3D), o renderizador (`src/nv2a_gl`, `src/nv2a_metal`, `src/nv2a_vulkan`), as janelas (`src/host_window_mac.m`, `src/host_android.c`, `src/host_window_win.c`) e o `CMakeLists.txt` |
| [`patches/`](patches/) | O patch do toolkit sobre o xboxrecomp v0.19.0 |
| [`punisher.sh`](punisher.sh), [`punisher.cmd`](punisher.cmd), [`recomplauncher.json`](recomplauncher.json) | O que o RecompLauncher executa (`--prepare` compila, `--play` joga; no Windows o `punisher.cmd` roda o `punisher.sh` no MSYS2) e o arquivo que diz a ele como |
| [`scripts/`](scripts/) | `rebuild.sh`, `setup_toolkit.sh`, `extract_xbe.py`, `run_mac.sh`, `package-recomplauncher.sh` |
| [`installer/`](installer/) | O instalador gráfico de macOS e Windows (`punisher_installer.py`), aberto pelos arquivos `Instalar The Punisher` na raiz |
| [`mods/pt-br/`](mods/pt-br/) | A tradução para português do Brasil, só o texto; os arquivos do jogo são montados a partir do seu disco |
| [`ROADMAP.pt-BR.md`](ROADMAP.pt-BR.md) | O que já foi feito e o que vem a seguir |
| [`docs/`](docs/) | Anotações, incluindo a pesquisa do Android e as [notas do build no Windows](docs/WINDOWS_NOTES.md) |

## Créditos e licença

Veja [CREDITS.pt-BR.md](CREDITS.pt-BR.md). O projeto usa a licença MIT; veja
[LICENSE](LICENSE). *The Punisher* é marca da Marvel, e o jogo pertence às
suas publicadoras. Este projeto não contém nenhum código ou arquivo deles.
