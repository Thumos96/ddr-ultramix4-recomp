#!/usr/bin/env python3
"""The DDR Ultramix 4 launcher: play the game, install its downloadable songs,
or build it, from one window.

    launch-desktop.cmd                     (Windows: double-click it)
    sh launch-desktop.sh                   (Linux)
    py -3 scripts/launcher.py              (either, from a terminal)

It shows whether the game is built, whether its files are in place and how
many downloadable song packs are installed, and offers:

  Play                          starts build/Release/ddr_ultramix4_recomp.exe
                                (build/ddr_ultramix4_recomp on Linux) and closes
  Install downloadable songs    opens scripts/install_dlc.py's window
  Build the game / Build again  runs build-desktop.cmd in its own console
                                (Linux: says to run sh build-desktop.sh)

and, under Xbox LIVE > New Account, what that choice in the game starts:
the game again (the default: Xbox Live is not available) or a program of
your choosing, kept as new_account_app in the game's settings file (the
in-game menu's Emulation tab sets the same).

The status is read again whenever the installer or the build finishes.
Apart from that one setting, nothing here changes the game or its settings.
"""

import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WINDOWS = os.name == "nt"
EXE = (ROOT / "build" / "Release" / "ddr_ultramix4_recomp.exe" if WINDOWS
       else ROOT / "build" / "ddr_ultramix4_recomp")

TITLE_ID = "4B4E0037"

sys.path.insert(0, str(Path(__file__).resolve().parent))
import install_dlc  # noqa: E402  (the E: drive and the installed packs)


def status():
    """(built, files found, packs, songs), read fresh."""
    drive = install_dlc.e_drive()
    files = (drive / "default.xbe").is_file()
    packs = install_dlc.all_installed_packs(drive)
    songs = sum(len(install_dlc.pack_songs(p)) for p in packs)
    return EXE.is_file(), files, drive, len(packs), songs


def settings_file():
    """The game's settings file, where recompose's recomp_settings_path puts
    it: RECOMP_DISPLAY_CONFIG, else <RECOMP_USER_DIR, or %APPDATA%\\xboxrecomp
    (Linux: $XDG_CONFIG_HOME or ~/.config, /xboxrecomp)>/titles/<id>.conf."""
    named = os.environ.get("RECOMP_DISPLAY_CONFIG")
    if named:
        return Path(named)
    base = os.environ.get("RECOMP_USER_DIR")
    if base:
        base = Path(base)
    elif WINDOWS:
        base = Path(os.environ.get("APPDATA") or Path.home()) / "xboxrecomp"
    else:
        base = Path(os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config") / "xboxrecomp"
    return base / "titles" / f"{TITLE_ID}.conf"


def read_setting(key):
    """A key's value in the settings file, or "" (the last line wins, as
    in the game)."""
    value = ""
    try:
        lines = settings_file().read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return value
    for line in lines:
        k, eq, v = line.strip().partition("=")
        if eq and k.strip() == key:
            value = v.strip()
    return value


def write_setting(key, value):
    """Sets one key in the settings file and keeps every other line; an empty
    value removes the key."""
    path = settings_file()
    try:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except FileNotFoundError:
        lines = []
    kept = [ln for ln in lines
            if not (ln.strip().partition("=")[1] and ln.strip().partition("=")[0].strip() == key)]
    if value:
        kept.append(f"{key} = {value}")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(kept) + "\n", encoding="utf-8")


def gui_python():
    """The Python to run the other windows with: pythonw on Windows, so no
    console opens beside them."""
    exe = Path(sys.executable)
    if WINDOWS and exe.name.lower() == "python.exe" and (exe.parent / "pythonw.exe").is_file():
        return str(exe.parent / "pythonw.exe")
    return sys.executable


def main():
    import tkinter as tk
    from tkinter import messagebox, ttk

    root = tk.Tk()
    root.title("DDR Ultramix 4")
    root.resizable(False, False)
    pad = {"padx": 14, "pady": 3}

    ttk.Label(root, text="Dance Dance Revolution Ultramix 4",
              font=("TkDefaultFont", 14, "bold")).grid(row=0, column=0, columnspan=2,
                                                       sticky="w", padx=14, pady=(14, 8))
    rows = {}
    for i, name in enumerate(("Game", "Game files", "Downloadable songs", "New Account")):
        ttk.Label(root, text=name + ":").grid(row=1 + i, column=0, sticky="nw", **pad)
        rows[name] = ttk.Label(root, wraplength=420, justify="left")
        rows[name].grid(row=1 + i, column=1, sticky="w", **pad)

    account = ttk.Frame(root)
    account.grid(row=5, column=1, sticky="w", padx=10, pady=(0, 3))
    account_pick = ttk.Button(account, text="Choose a program...")
    account_reset = ttk.Button(account, text="Restart the game instead")
    account_pick.grid(row=0, column=0, padx=4)
    account_reset.grid(row=0, column=1, padx=4)

    buttons = ttk.Frame(root)
    buttons.grid(row=6, column=0, columnspan=2, sticky="ew", padx=10, pady=(12, 14))
    play_btn = ttk.Button(buttons, text="Play", width=14)
    dlc_btn = ttk.Button(buttons, text="Install downloadable songs...")
    build_btn = ttk.Button(buttons, text="Build the game")
    close_btn = ttk.Button(buttons, text="Close", command=root.destroy)
    for i, b in enumerate((play_btn, dlc_btn, build_btn, close_btn)):
        b.grid(row=0, column=i, padx=4)

    busy = {"proc": None}

    def refresh():
        built, files, drive, packs, songs = status()
        rows["Game"].config(text="built" if built else
                            "not built yet: press Build the game (it needs your disc image in rom/)")
        rows["Game files"].config(text=f"found in {drive}" if files else
                                  "not in place yet: building puts them in game/, or the game "
                                  "asks for your disc image or game folder when it first starts")
        rows["Downloadable songs"].config(
            text=(f"{packs} pack(s) installed, {songs} song(s)" if packs else "none installed")
            + ("" if files else " (install them after the game files are in place)"))
        app = read_setting("new_account_app")
        rows["New Account"].config(
            text=(f"starts {app}" if app else
                  "restarts the game (Xbox Live is not available)")
            + " when you choose Xbox LIVE > New Account")
        account_reset.config(state="normal" if app else "disabled")
        idle = busy["proc"] is None
        play_btn.config(state="normal" if built and idle else "disabled")
        dlc_btn.config(state="normal" if files and idle else "disabled")
        build_btn.config(text="Build again" if built else "Build the game",
                         state="normal" if idle else "disabled")
        (play_btn if built else build_btn).focus_set()

    def wait_for(proc):
        busy["proc"] = proc
        refresh()

        def poll():
            if proc.poll() is None:
                root.after(500, poll)
            else:
                busy["proc"] = None
                refresh()
        root.after(500, poll)

    def play():
        flags = 0x00000008 if WINDOWS else 0          # DETACHED_PROCESS
        try:
            subprocess.Popen([str(EXE)], cwd=str(EXE.parent), creationflags=flags,
                             stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL, close_fds=True)
        except OSError as e:
            messagebox.showerror("DDR Ultramix 4", f"Could not start the game:\n{e}")
            return
        root.destroy()

    def install_songs():
        try:
            wait_for(subprocess.Popen([gui_python(), str(ROOT / "scripts" / "install_dlc.py")],
                                      cwd=str(ROOT)))
        except OSError as e:
            messagebox.showerror("DDR Ultramix 4", f"Could not open the installer:\n{e}")

    def build():
        if not WINDOWS:
            messagebox.showinfo("DDR Ultramix 4", "Run this in a terminal in the game's folder:\n\n"
                                                "    sh build-desktop.sh")
            return
        try:
            wait_for(subprocess.Popen(["cmd", "/c", str(ROOT / "build-desktop.cmd")], cwd=str(ROOT),
                                      creationflags=subprocess.CREATE_NEW_CONSOLE))
        except OSError as e:
            messagebox.showerror("DDR Ultramix 4", f"Could not start the build:\n{e}")

    def choose_account_app():
        from tkinter import filedialog
        start = read_setting("new_account_app")
        picked = filedialog.askopenfilename(
            parent=root, title="Program for Xbox LIVE > New Account",
            initialdir=str(Path(start).parent) if start and Path(start).is_absolute()
            else str(EXE.parent if EXE.parent.is_dir() else ROOT),
            filetypes=[("Programs", "*.exe *.cmd *.bat"), ("All files", "*")] if WINDOWS
            else [("All files", "*")])
        if not picked:
            return
        if ";" in picked:
            messagebox.showerror("DDR Ultramix 4", "The game cannot start a program whose "
                                 "path has a ';' in it. Choose one somewhere else.")
            return
        set_account_app(str(Path(picked)))

    def set_account_app(value):
        try:
            write_setting("new_account_app", value)
        except OSError as e:
            messagebox.showerror("DDR Ultramix 4", f"Could not save the setting:\n{e}")
        refresh()

    account_pick.config(command=choose_account_app)
    account_reset.config(command=lambda: set_account_app(""))
    play_btn.config(command=play)
    dlc_btn.config(command=install_songs)
    build_btn.config(command=build)
    root.bind("<Return>", lambda _e: (play() if busy["proc"] is None and EXE.is_file() else None))
    root.bind("<Escape>", lambda _e: root.destroy())
    refresh()
    root.mainloop()


if __name__ == "__main__":
    main()
