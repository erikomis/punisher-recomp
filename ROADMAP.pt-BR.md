# Roadmap

🌐 [English](ROADMAP.md) · **Português (BR)**

Situação do port nativo de The Punisher (Xbox original, EUA, `54510018`) e
o que vem a seguir. `[x]` = feito e verificado; `[ ]` = a fazer.

## Resumo (2026-12-21)

- **Roda:** boot, vídeos de abertura, menus, perfis, a cutscene do
  interrogatório no motor do jogo e a primeira missão inteira (o beco da
  boca de fumo) com jogador, inimigos, HUD, áudio e controle, no macOS, no
  Android e no Windows.
- **Desempenho:**
  - Mac (Metal): 60 fps estáveis em 1080p num M4 Pro.
  - Android (Vulkan): 60 fps travados no gameplay, inclusive no frame mais
    pesado da primeira fase (6.459 draws), em classe 720p (1280×960) com
    MSAA 4x. As cutscenes no motor do jogo ficam entre 45 e 57 fps.
  - Windows (Vulkan): 58–60 fps nos menus e cutscenes, 60 na primeira
    missão depois que os shaders dela são compilados.
- **Estabilidade:** o travamento do Start/vibração foi corrigido. Nenhum
  travamento em seis testes longos no Mac nem em cerca de 6 minutos de
  gameplay a 60 fps no tablet.
- **Idioma:** tradução completa para português do Brasil (menus, tabelas,
  legendas e tutoriais), montada a partir do seu próprio disco. É o padrão;
  o inglês continua a uma chave de distância.
- **Releases:** v0.1.0 para macOS no GitHub e no RecompLauncher
  (2026-12-19). Ainda não há release de Android nem de Windows.
- **Falta:** 60 fps nas cutscenes do Android, temperatura estável no
  tablet, APK montado a partir do seu disco, fases seguintes, controles de
  verdade.

---

## Feito

### Port e estabilidade

- [x] Recompilação estática com o xboxrecomp v0.19.0: umas 11 mil funções
      traduzidas para C, com o patch do toolkit em [`patches/`](patches/) e
      no fork [erikomis/xboxrecomp](https://github.com/erikomis/xboxrecomp).
- [x] Arquivos do disco lidos direto da ISO (sem extrair, no macOS e no
      Android).
- [x] Reuso da memória contígua, pushbuffers gravados, fences sem kick, o
      evento de ocupado do D3D, a leitura por DMA, o semáforo achado pelo
      device do D3D (detalhes no [README](README.pt-BR.md#o-que-foi-preciso-para-ficar-jogável)).
- [x] Vertex blending de função fixa: os personagens aparecem nas cutscenes
      e na fase.
- [x] **O travamento do Start/vibração.** A chamada de vibração do XAPI sobe
      para DISPATCH como única trava contra a DPC do USB; com threads
      rodando em paralelo, a DPC rodava junto e a resposta se perdia (e, no
      Android, a lista de transferências do OHCI corrompia). A trava
      DISPATCH de uma CPU do toolkit agora vem ligada
      (`RECOMP_DISPATCH_GATE=1`), e os registradores de status do OHCI são
      atualizados de forma atômica. Limpo em 3×400 s pausando sem parar e
      3×11 min jogando.
- [x] A espera de fence do D3D dorme numa variável de condição em vez de
      girar (`PUNISHER_HOST_FENCE_WAIT`).

### Gráficos

- [x] Back-end Metal no macOS e Vulkan no Android e no Windows, os dois
      atrás do mesmo front-end NV2A.
- [x] Resolução interna de 480p a 4K, MSAA 4x por padrão, SMAA opcional,
      filtro anisotrópico 16x.
- [x] Widescreen experimental (`PUNISHER_WIDESCREEN=1`) em todas as
      plataformas.

### Desempenho

- [x] Frame mais pesado no Android (6.459 draws): 31–33 fps → **60.0
      travados**.
  - Gravação do Vulkan numa thread própria, vertex buffers mantidos,
    uniforms enviados só quando mudam.
  - Constantes de transformação enviadas em blocos em vez de palavra por
    palavra.
  - **Draws repetidos:** três em cada quatro draws só trazem a própria
    geometria, então o programa, os uniforms, as texturas e o estado de
    render deles não são reenviados (52 → 60 fps nesse frame; frames
    idênticos no Mac com e sem).
  - Métodos de geometria (índices, begin/end, endereços de array)
    resolvidos numa função de entrada pequena, e qualquer outro método vai
    direto ao seu case depois da primeira vez (cutscenes de 42–44 → 45–57
    fps).
  - Traps dos registradores do APU no Android respondidos antes da cadeia
    de sinais do ART, que levava cerca de um quinto da thread do jogo nas
    cutscenes.
  - `D3DXMatrixMultiply` nativa.
  - Hash em NEON, push descriptors, cache de shaders de função fixa
    ([docs/VULKAN_ANDROID_WINDOWS.md](docs/VULKAN_ANDROID_WINDOWS.md)).
- [x] CPU no Mac: a thread de ack do NV2A cochila quando não há trabalho
      (94 % de um núcleo → 37–89 %); o Metal mantém os vertex buffers e pula
      uniforms que não mudaram.
- [x] Threads ocupadas nos núcleos grandes e uma sessão de dicas de
      desempenho (ADPF) no Android.

### Plataformas e instalação

- [x] macOS: entrada no RecompLauncher que compila o jogo a partir do seu
      disco, com configurações, backup dos saves e mods ([README](README.pt-BR.md#jogar-pelo-recomplauncher)).
- [x] macOS e Windows: instalador gráfico
      (`Instalar The Punisher (Mac).command`, `Instalar The Punisher
      (Windows).bat`) que escolhe a ISO, o idioma, a resolução, o MSAA e o
      widescreen, compila o jogo e cria um atalho na Mesa.
- [x] Android: APK com controles de toque na tela; segurar Start + Back por
      dois segundos sai do jogo.
- [x] Windows: build MinGW-w64 com o back-end Vulkan
      ([docs/WINDOWS_NOTES.md](docs/WINDOWS_NOTES.md)).

### Tradução

- [x] Português do Brasil: 1.356 textos nas sete tabelas e 2.183 legendas e
      tutoriais em 97 arquivos de fase, com os acentos que as fontes do jogo
      conseguem mostrar. Os arquivos são remontados a partir do seu disco
      por [`scripts/build_ptbr_mod.py`](scripts/build_ptbr_mod.py); no
      repositório fica só o texto traduzido.
- [x] `PUNISHER_LANG=pt-br` (padrão) ou `en` no macOS, no Windows e no
      Android.

---

## A seguir

### Android: 60 fps em tudo

- [ ] **Cutscenes a 60.** Nelas o jogo espera a GPU de 100 a 200 vezes por
      segundo (vários fences por frame) e nenhuma thread fica saturada, então
      o custo é a ida e volta jogo → leitura do pushbuffer → fence → jogo.
  - [ ] Medir a mudança no executor que para de acompanhar a geometria para
        o rasterizador por software enquanto o front-end da GPU desenha
        (escrita, conferida no Mac, ainda não no tablet).
  - [ ] Medir a thread de leitura sem o cochilo (`RECOMP_ACK_IDLE_US=0`)
        para ver se o tempo de reação dela a um kick entra na espera.
  - [ ] Se entrar, acordar essa thread a partir do kick do D3D em vez de
        ficar consultando.
- [ ] **Temperatura estável.** O tablet chega a 78–85 °C depois de alguns
      minutos. Testar a tela a 60 Hz em vez de 120 (`PUNISHER_DISPLAY_HZ=60`)
      numa sessão longa, e continuar cortando trabalho.
- [ ] Um teste de 30 minutos a 60 fps com a temperatura registrada.

### Releases

- [ ] Android: montar o APK a partir do disco do jogador (como o launcher
      dos ports de Resistance), depois uma release de Android.
- [ ] Release de Windows, depois que a ISO puder ser lida sem extrair (o
      leitor de ISO do toolkit é só POSIX).

### Jogo

- [ ] Jogar as fases seguintes.
- [ ] Testar controles de verdade (Xbox, PlayStation, Switch Pro, 8BitDo).
- [ ] Os momentos altos do vídeo de abertura estouram rapidinho.
- [ ] Widescreen: objetos nas bordas somem porque o corte é feito para 4:3.

### Mac

- [ ] Baixar mais o uso de CPU: levar o que o lado Vulkan faz. Os draws
      repetidos são código do front-end, mas só vêm ligados no Vulkan;
      medir no Metal (`RECOMP_GL_REPEAT_DRAWS=1`, frames idênticos já
      conferidos) e ligar lá se ajudar.
