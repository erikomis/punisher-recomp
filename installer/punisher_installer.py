#!/usr/bin/env python3
"""
The Punisher Recomp — Graphical Installer & Launcher (macOS & Windows).

Lets players pick their own Xbox ISO, choose Portuguese (BR) or English,
configure resolution / MSAA / widescreen, build the game automatically without
typing commands, and create a clickable Desktop app/shortcut:
  - macOS:   ~/Desktop/The Punisher.app  (+ Configurar The Punisher.app)
  - Windows: %USERPROFILE%\\Desktop\\The Punisher.lnk (+ Configurar The Punisher.lnk)
"""
import argparse
import json
import os
import platform
import queue
import shutil
import stat
import subprocess
import sys
import threading

IS_MAC = platform.system() == "Darwin"
IS_WIN = platform.system() == "Windows"

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
CONFIG_PATH = os.path.join(ROOT, "punisher_config.json")
GAME_DIR = os.path.join(ROOT, "game_files")


def default_iso():
    candidates = [
        os.path.join(os.path.expanduser("~"), "Downloads", "Punisher, The (USA)", "Punisher, The (USA).iso"),
        os.path.join(os.path.expanduser("~"), "Downloads", "Punisher, The (USA).iso"),
        os.path.join(GAME_DIR, "punisher.iso"),
        os.path.join(ROOT, "punisher.iso"),
    ]
    for c in candidates:
        if os.path.isfile(c):
            return c
    return ""


def load_config():
    cfg = {
        "iso": default_iso(),
        "lang": "pt-br",
        "res": "1080p",
        "msaa": "4",
        "widescreen": False,
        "mouse": True,
        "mouse_sens": "1",
        "mouse_invert": False,
    }
    if os.path.isfile(CONFIG_PATH):
        try:
            with open(CONFIG_PATH, "r", encoding="utf-8") as f:
                cfg.update(json.load(f))
        except Exception:
            pass
    return cfg


def save_config(cfg):
    with open(CONFIG_PATH, "w", encoding="utf-8") as f:
        json.dump(cfg, f, indent=2, ensure_ascii=False)


def game_binary_path():
    if IS_WIN:
        return os.path.join(ROOT, "game", "build", "punisher_recomp.exe")
    return os.path.join(ROOT, "game", "build", "punisher_recomp")


def apply_language_toggle(lang, iso_path="", log_fn=None):
    """Switch between PT-BR and English in O(1) via data/ <-> data.ptbr_off/."""
    d_on = os.path.join(GAME_DIR, "data")
    d_off = os.path.join(GAME_DIR, "data.ptbr_off")
    vpp_on = os.path.join(d_on, "tables.vpp")
    vpp_off = os.path.join(d_off, "tables.vpp")
    os.makedirs(GAME_DIR, exist_ok=True)

    if lang == "en":
        if os.path.isfile(vpp_on) and not os.path.exists(d_off):
            os.rename(d_on, d_off)
            if log_fn:
                log_fn("[Idioma] Alternado para English (Original).")
        return True

    # PT-BR requested
    if os.path.isfile(vpp_off):
        if os.path.isdir(d_on):
            try:
                os.rmdir(d_on)
            except OSError:
                pass
        if not os.path.exists(d_on):
            os.rename(d_off, d_on)
            if log_fn:
                log_fn("[Idioma] Tradução Português (BR) ativada.")
            return True

    if os.path.isfile(vpp_on):
        if log_fn:
            log_fn("[Idioma] Tradução Português (BR) já instalada.")
        return True

    builder = os.path.join(ROOT, "scripts", "build_ptbr_mod.py")
    if iso_path and os.path.isfile(iso_path) and os.path.isfile(builder):
        if log_fn:
            log_fn("[Idioma] Gerando tradução PT-BR completa (menus + 97 fases)...")
        proc = subprocess.Popen(
            [sys.executable, builder, "--iso", iso_path, "--install-dir", GAME_DIR],
            cwd=ROOT,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        for line in proc.stdout:
            if log_fn:
                log_fn(line.rstrip())
        proc.wait()
        return proc.returncode == 0
    return False


def create_mac_app_bundle(app_path, bundle_name, bundle_id, exec_script):
    macos_dir = os.path.join(app_path, "Contents", "MacOS")
    os.makedirs(macos_dir, exist_ok=True)
    plist_path = os.path.join(app_path, "Contents", "Info.plist")
    exec_path = os.path.join(macos_dir, "launcher")
    plist = f"""<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>{bundle_name}</string>
  <key>CFBundleDisplayName</key><string>{bundle_name}</string>
  <key>CFBundleIdentifier</key><string>{bundle_id}</string>
  <key>CFBundleVersion</key><string>0.3.0</string>
  <key>CFBundleExecutable</key><string>launcher</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>LSMinimumSystemVersion</key><string>12.0</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>CFBundleIconFile</key><string>punisher</string>
</dict>
</plist>
"""
    with open(plist_path, "w", encoding="utf-8") as f:
        f.write(plist)
    # The icon (game/assets/icon/punisher.icns, drawn by scripts/make_icon.py).
    icns = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                        "game", "assets", "icon", "punisher.icns")
    if os.path.isfile(icns):
        res_dir = os.path.join(app_path, "Contents", "Resources")
        os.makedirs(res_dir, exist_ok=True)
        shutil.copyfile(icns, os.path.join(res_dir, "punisher.icns"))
    with open(exec_path, "w", encoding="utf-8") as f:
        f.write(exec_script)
    os.chmod(exec_path, os.stat(exec_path).st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def create_desktop_shortcuts(log_fn=None):
    desktop = os.path.join(os.path.expanduser("~"), "Desktop")
    os.makedirs(desktop, exist_ok=True)

    if IS_MAC:
        play_app = os.path.join(desktop, "The Punisher.app")
        cfg_app = os.path.join(desktop, "Configurar The Punisher.app")
        py = sys.executable or "/usr/bin/python3"
        play_script = f"""#!/bin/bash
export PATH="/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin"
exec "{py}" "{os.path.join(ROOT, 'installer', 'punisher_installer.py')}" --play
"""
        cfg_script = f"""#!/bin/bash
export PATH="/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin"
exec "{py}" "{os.path.join(ROOT, 'installer', 'punisher_installer.py')}"
"""
        create_mac_app_bundle(play_app, "The Punisher", "io.github.erikomis.punisher.play", play_script)
        create_mac_app_bundle(cfg_app, "Configurar The Punisher", "io.github.erikomis.punisher.config", cfg_script)
        if log_fn:
            log_fn(f"[Atalho] Criado na Área de Trabalho: {play_app}")
            log_fn(f"[Atalho] Criado na Área de Trabalho: {cfg_app}")
        return [play_app, cfg_app]

    if IS_WIN:
        pyw = shutil.which("pythonw") or sys.executable
        installer_py = os.path.join(ROOT, "installer", "punisher_installer.py")
        shortcuts = [
            (os.path.join(desktop, "The Punisher.lnk"), f'"{installer_py}" --play', "Jogar The Punisher"),
            (os.path.join(desktop, "Configurar The Punisher.lnk"), f'"{installer_py}"', "Configurar idioma e gráficos de The Punisher"),
        ]
        created = []
        for lnk_path, args, desc in shortcuts:
            ps = (
                "$s = (New-Object -COM WScript.Shell).CreateShortcut('{}');"
                "$s.TargetPath = '{}';"
                "$s.Arguments = '{}';"
                "$s.WorkingDirectory = '{}';"
                "$s.Description = '{}';"
                "$s.Save()"
            ).format(
                lnk_path.replace("'", "''"),
                pyw.replace("'", "''"),
                args.replace("'", "''"),
                ROOT.replace("'", "''"),
                desc.replace("'", "''"),
            )
            subprocess.run(["powershell", "-NoProfile", "-Command", ps], check=True)
            created.append(lnk_path)
            if log_fn:
                log_fn(f"[Atalho] Criado na Área de Trabalho: {lnk_path}")
        return created

    return []


def launch_game(cfg):
    apply_language_toggle(cfg.get("lang", "pt-br"), cfg.get("iso", ""))
    env = os.environ.copy()
    env["PUNISHER_GAME_DIR"] = GAME_DIR
    if cfg.get("iso"):
        env["PUNISHER_ISO"] = cfg["iso"]
    env["PUNISHER_LANG"] = cfg.get("lang", "pt-br")
    env["PUNISHER_RES"] = cfg.get("res", "1080p")
    env["PUNISHER_MSAA"] = str(cfg.get("msaa", "4"))
    env["PUNISHER_WIDESCREEN"] = "1" if cfg.get("widescreen") else "0"
    env["PUNISHER_MOUSE"] = "1" if cfg.get("mouse", True) else "0"
    env["PUNISHER_MOUSE_SENS"] = str(cfg.get("mouse_sens", "1"))
    env["PUNISHER_MOUSE_INVERT"] = "1" if cfg.get("mouse_invert") else "0"
    env["RECOMP_AC97_READY"] = "1"
    env["RECOMP_VBLANK"] = "paced"
    env["RECOMP_TITLE_KEVENTS"] = "1"
    env["RECOMP_GUEST_LOCK"] = "1"

    bin_path = game_binary_path()
    if not os.path.isfile(bin_path):
        return False, f"Executável não encontrado: {bin_path}\nClique primeiro em 'Instalar / Preparar Jogo'."
    subprocess.Popen([bin_path], cwd=ROOT, env=env)
    return True, "Jogo iniciado!"


def find_msys2_bash():
    for p in (
        r"C:\msys64\usr\bin\bash.exe",
        r"C:\msys2\usr\bin\bash.exe",
        os.path.expanduser(r"~\msys64\usr\bin\bash.exe"),
    ):
        if os.path.isfile(p):
            return p
    return shutil.which("bash")


def run_prepare_and_install(cfg, log_fn, progress_fn):
    iso = cfg.get("iso", "").strip()
    if not iso or not os.path.exists(iso):
        raise RuntimeError("Selecione primeiro a ISO (ou pasta extraída) de The Punisher (USA).")

    save_config(cfg)
    progress_fn(10, "Verificando build do jogo...")

    bin_path = game_binary_path()
    if not os.path.isfile(bin_path):
        if IS_MAC:
            log_fn("[Mac] Executando preparo e compilação (./punisher.sh --prepare)...")
            env = os.environ.copy()
            env["PATH"] = "/opt/homebrew/bin:/usr/local/bin:" + env.get("PATH", "")
            proc = subprocess.Popen(
                [os.path.join(ROOT, "punisher.sh"), "--prepare", "--game", iso],
                cwd=ROOT,
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
            for line in proc.stdout:
                s = line.rstrip()
                log_fn(s)
                if s.startswith("progress "):
                    parts = s.split(" ", 2)
                    try:
                        pct = 10 + int(float(parts[1]) * 60)
                        progress_fn(min(pct, 70), parts[2] if len(parts) > 2 else "Compilando...")
                    except Exception:
                        pass
            proc.wait()
            if proc.returncode != 0:
                raise RuntimeError(f"Falha ao preparar/compilar no Mac (código {proc.returncode}).")
        elif IS_WIN:
            bash = find_msys2_bash()
            if not bash:
                raise RuntimeError(
                    "MSYS2 não encontrado em C:\\msys64.\n"
                    "Instale o MSYS2 (https://www.msys2.org/) e clique novamente em Instalar."
                )
            log_fn("[Windows] Preparando dependências e compilando via MSYS2 MINGW64...")
            env = os.environ.copy()
            env["MSYSTEM"] = "MINGW64"
            env["CHERE_INVOKING"] = "1"
            env["PUNISHER_ISO"] = iso
            cmd = "scripts/windows/setup_deps.sh && scripts/rebuild.sh"
            proc = subprocess.Popen(
                [bash, "-lc", cmd],
                cwd=ROOT,
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
            for line in proc.stdout:
                log_fn(line.rstrip())
            proc.wait()
            if proc.returncode != 0:
                raise RuntimeError(f"Falha ao compilar no Windows (código {proc.returncode}).")
    else:
        log_fn(f"[Build] Executável já pronto: {bin_path}")

    progress_fn(75, "Configurando idioma...")
    apply_language_toggle(cfg.get("lang", "pt-br"), iso, log_fn=log_fn)

    progress_fn(90, "Criando atalhos na Área de Trabalho...")
    create_desktop_shortcuts(log_fn=log_fn)
    progress_fn(100, "Tudo pronto! Atalho criado na Área de Trabalho.")


def run_gui():
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk

    cfg = load_config()
    root = tk.Tk()
    root.title("The Punisher — Instalador & Launcher")
    root.geometry("680x590")
    root.minsize(640, 560)
    root.configure(bg="#121215")

    style = ttk.Style()
    try:
        style.theme_use("clam")
    except Exception:
        pass
    style.configure("TProgressbar", troughcolor="#25252B", background="#C81E1E", thickness=10)

    BG = "#121215"
    CARD = "#1B1B20"
    FG = "#F3F4F6"
    MUTED = "#9CA3AF"
    RED = "#C81E1E"
    RED_HOVER = "#E02424"

    # Header
    hdr = tk.Frame(root, bg="#0B0B0D", padx=20, pady=14)
    hdr.pack(fill="x")
    tk.Label(hdr, text="THE PUNISHER — RECOMP", fg="#FFFFFF", bg="#0B0B0D",
             font=("Helvetica", 18, "bold")).pack(anchor="w")
    plat_lbl = "macOS (Metal)" if IS_MAC else ("Windows (Vulkan)" if IS_WIN else platform.system())
    tk.Label(hdr, text=f"Instalador Gráfico & Seletor de Idioma  •  {plat_lbl}",
             fg=MUTED, bg="#0B0B0D", font=("Helvetica", 11)).pack(anchor="w", pady=(2, 0))

    body = tk.Frame(root, bg=BG, padx=18, pady=12)
    body.pack(fill="both", expand=True)

    # 1. ISO picker
    c1 = tk.Frame(body, bg=CARD, padx=14, pady=10)
    c1.pack(fill="x", pady=(0, 10))
    tk.Label(c1, text="1. Imagem do Jogo (ISO Xbox USA ou pasta extraída)",
             fg=FG, bg=CARD, font=("Helvetica", 12, "bold")).pack(anchor="w")
    row1 = tk.Frame(c1, bg=CARD)
    row1.pack(fill="x", pady=(6, 0))
    iso_var = tk.StringVar(value=cfg.get("iso", ""))
    iso_entry = tk.Entry(row1, textvariable=iso_var, bg="#26262E", fg=FG,
                         insertbackground=FG, relief="flat", font=("Helvetica", 11))
    iso_entry.pack(side="left", fill="x", expand=True, ipady=5, padx=(0, 8))

    def browse_iso():
        p = filedialog.askopenfilename(
            title="Selecione Punisher, The (USA).iso",
            filetypes=[("Xbox ISO", "*.iso *.xiso"), ("Todos os arquivos", "*.*")],
        )
        if p:
            iso_var.set(p)

    tk.Button(row1, text="Selecionar ISO...", command=browse_iso,
              bg="#2D2D36", fg=FG, activebackground="#3C3C47", activeforeground=FG,
              relief="flat", padx=12, pady=5, cursor="hand2").pack(side="right")

    # 2. Language selector
    c2 = tk.Frame(body, bg=CARD, padx=14, pady=10)
    c2.pack(fill="x", pady=(0, 10))
    tk.Label(c2, text="2. Idioma do Jogo / Game Language (Opcional)",
             fg=FG, bg=CARD, font=("Helvetica", 12, "bold")).pack(anchor="w")
    lang_var = tk.StringVar(value=cfg.get("lang", "pt-br"))
    lrow = tk.Frame(c2, bg=CARD)
    lrow.pack(fill="x", pady=(6, 0))
    tk.Radiobutton(
        lrow, text="Português (Brasil) — Menus, HUD e todas as legendas",
        variable=lang_var, value="pt-br", bg=CARD, fg=FG, selectcolor="#26262E",
        activebackground=CARD, activeforeground=FG, font=("Helvetica", 11)
    ).pack(anchor="w")
    tk.Radiobutton(
        lrow, text="English (Original) — Sem tradução",
        variable=lang_var, value="en", bg=CARD, fg=FG, selectcolor="#26262E",
        activebackground=CARD, activeforeground=FG, font=("Helvetica", 11)
    ).pack(anchor="w", pady=(2, 0))

    # 3. Graphics options
    c3 = tk.Frame(body, bg=CARD, padx=14, pady=10)
    c3.pack(fill="x", pady=(0, 10))
    tk.Label(c3, text="3. Qualidade Gráfica (60 FPS + 16x Anisotrópico)",
             fg=FG, bg=CARD, font=("Helvetica", 12, "bold")).pack(anchor="w")
    grow = tk.Frame(c3, bg=CARD)
    grow.pack(fill="x", pady=(6, 0))

    tk.Label(grow, text="Resolução:", fg=MUTED, bg=CARD, font=("Helvetica", 11)).pack(side="left")
    res_var = tk.StringVar(value=cfg.get("res", "1080p"))
    res_menu = tk.OptionMenu(grow, res_var, "720p", "1080p", "1440p", "4k")
    res_menu.configure(bg="#26262E", fg=FG, highlightthickness=0, relief="flat")
    res_menu.pack(side="left", padx=(6, 18))

    tk.Label(grow, text="MSAA:", fg=MUTED, bg=CARD, font=("Helvetica", 11)).pack(side="left")
    msaa_var = tk.StringVar(value=str(cfg.get("msaa", "4")))
    msaa_menu = tk.OptionMenu(grow, msaa_var, "4", "2", "1")
    msaa_menu.configure(bg="#26262E", fg=FG, highlightthickness=0, relief="flat")
    msaa_menu.pack(side="left", padx=(6, 18))

    wide_var = tk.BooleanVar(value=bool(cfg.get("widescreen", False)))
    tk.Checkbutton(
        grow, text="Widescreen 16:9", variable=wide_var,
        bg=CARD, fg=FG, selectcolor="#26262E",
        activebackground=CARD, activeforeground=FG, font=("Helvetica", 11)
    ).pack(side="left")

    mrow = tk.Frame(c3, bg=CARD)
    mrow.pack(fill="x", pady=(6, 0))
    mouse_var = tk.BooleanVar(value=bool(cfg.get("mouse", True)))
    tk.Checkbutton(
        mrow, text="Mira com o mouse", variable=mouse_var,
        bg=CARD, fg=FG, selectcolor="#26262E",
        activebackground=CARD, activeforeground=FG, font=("Helvetica", 11)
    ).pack(side="left")
    tk.Label(mrow, text="Sensibilidade:", fg=MUTED, bg=CARD, font=("Helvetica", 11)).pack(side="left", padx=(18, 0))
    sens_var = tk.StringVar(value=str(cfg.get("mouse_sens", "1")))
    sens_menu = tk.OptionMenu(mrow, sens_var, "0.25", "0.5", "0.75", "1", "1.5", "2", "3", "4")
    sens_menu.configure(bg="#26262E", fg=FG, highlightthickness=0, relief="flat")
    sens_menu.pack(side="left", padx=(6, 18))
    inv_var = tk.BooleanVar(value=bool(cfg.get("mouse_invert", False)))
    tk.Checkbutton(
        mrow, text="Inverter eixo Y", variable=inv_var,
        bg=CARD, fg=FG, selectcolor="#26262E",
        activebackground=CARD, activeforeground=FG, font=("Helvetica", 11)
    ).pack(side="left")

    # Progress & log
    status_var = tk.StringVar(value="Pronto para instalar ou jogar.")
    tk.Label(body, textvariable=status_var, fg=MUTED, bg=BG, font=("Helvetica", 10)).pack(anchor="w")
    pbar = ttk.Progressbar(body, mode="determinate", maximum=100)
    pbar.pack(fill="x", pady=(4, 8))

    log_box = tk.Text(body, height=7, bg="#0D0D10", fg="#D1D5DB", relief="flat",
                      font=("Courier", 10), state="disabled")
    log_box.pack(fill="both", expand=True, pady=(0, 10))

    q = queue.Queue()

    def ui_log(msg):
        q.put(("log", msg))

    def ui_prog(val, text):
        q.put(("prog", (val, text)))

    def current_cfg():
        return {
            "iso": iso_var.get().strip(),
            "lang": lang_var.get(),
            "res": res_var.get(),
            "msaa": msaa_var.get(),
            "widescreen": wide_var.get(),
            "mouse": mouse_var.get(),
            "mouse_sens": sens_var.get(),
            "mouse_invert": inv_var.get(),
        }

    # Action buttons
    brow = tk.Frame(body, bg=BG)
    brow.pack(fill="x")

    btn_install = tk.Button(
        brow, text="Instalar / Criar Atalho na Área de Trabalho",
        bg=RED, fg="#FFFFFF", activebackground=RED_HOVER, activeforeground="#FFFFFF",
        relief="flat", font=("Helvetica", 12, "bold"), padx=14, pady=9, cursor="hand2"
    )
    btn_install.pack(side="left", fill="x", expand=True, padx=(0, 8))

    btn_play = tk.Button(
        brow, text="Jogar Agora",
        bg="#2563EB", fg="#FFFFFF", activebackground="#3B82F6", activeforeground="#FFFFFF",
        relief="flat", font=("Helvetica", 12, "bold"), padx=18, pady=9, cursor="hand2"
    )
    btn_play.pack(side="right")

    def set_busy(busy):
        st = "disabled" if busy else "normal"
        btn_install.configure(state=st)
        btn_play.configure(state=st)

    def on_install():
        c = current_cfg()
        set_busy(True)
        pbar["value"] = 0
        ui_log("=== Iniciando instalação / configuração ===")

        def worker():
            try:
                run_prepare_and_install(c, ui_log, ui_prog)
                q.put(("done", "Instalação concluída!\n\nAtalhos criados na Área de Trabalho:\n• The Punisher\n• Configurar The Punisher"))
            except Exception as e:
                q.put(("err", str(e)))

        threading.Thread(target=worker, daemon=True).start()

    def on_play():
        c = current_cfg()
        save_config(c)
        ok, msg = launch_game(c)
        if not ok:
            messagebox.showwarning("The Punisher", msg)
        else:
            ui_log(f"[Launcher] {msg} (idioma={c['lang']}, {c['res']}, {c['msaa']}x MSAA)")

    btn_install.configure(command=on_install)
    btn_play.configure(command=on_play)

    def poll():
        try:
            while True:
                kind, payload = q.get_nowait()
                if kind == "log":
                    log_box.configure(state="normal")
                    log_box.insert("end", payload + "\n")
                    log_box.see("end")
                    log_box.configure(state="disabled")
                elif kind == "prog":
                    val, text = payload
                    pbar["value"] = val
                    status_var.set(text)
                elif kind == "done":
                    set_busy(False)
                    messagebox.showinfo("The Punisher — Pronto!", payload)
                elif kind == "err":
                    set_busy(False)
                    status_var.set("Erro na instalação.")
                    messagebox.showerror("Erro", payload)
        except queue.Empty:
            pass
        root.after(100, poll)

    root.after(100, poll)
    root.mainloop()


def main():
    ap = argparse.ArgumentParser(description="The Punisher Graphical Installer & Launcher")
    ap.add_argument("--play", action="store_true", help="Launch the game directly using saved config")
    ap.add_argument("--create-desktop", action="store_true", help="Create Desktop shortcuts from saved config")
    ap.add_argument("--lang", choices=["pt-br", "en"], default=None, help="Set language before action")
    args = ap.parse_args()

    cfg = load_config()
    if args.lang:
        cfg["lang"] = args.lang
        save_config(cfg)

    if args.play:
        ok, msg = launch_game(cfg)
        if not ok:
            print(msg, file=sys.stderr)
            sys.exit(1)
        return

    if args.create_desktop:
        apply_language_toggle(cfg["lang"], cfg.get("iso", ""), log_fn=print)
        create_desktop_shortcuts(log_fn=print)
        return

    run_gui()


if __name__ == "__main__":
    main()
