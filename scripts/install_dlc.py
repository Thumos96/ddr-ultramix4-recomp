#!/usr/bin/env python3
"""Install DDR Ultramix 4's downloadable songs from your own DLC disc images.

    py -3 scripts/install_dlc.py                (a window: add the discs, Install)
    py -3 scripts/install_dlc.py --iso "DLC installer 1.iso" "DLC installer 2.iso"
    py -3 scripts/install_dlc.py --resign       (after adding or changing a console backup)
    py -3 scripts/install_dlc.py --list         (what is installed, and whether it is signed)

Double-clicking scripts/install_dlc.pyw opens the same window without a
console.

Ultramix 4 plays the Xbox Live song packs of all four games. Its certificate
lists DDR Ultramix (4B4E0019), Ultramix 2 (4B4E0021) and Ultramix 3 (4B4E0029)
as alternate titles, and its song loader (sub_0007B410) mounts each of those in
turn (XMountAlternateTitle, which links a drive letter to E:\\TDATA\\<title>)
and lists its packs, besides those of T:\\, its own. So this takes the packs of
all four from the DLC installer discs ("DDRU1 & DSU1", "DDRU2 & DSU2",
"DDRU3 & DSU3" and "DDRU4 DLC Installer"), which hold them in the console's
own layout, content/$c/<title><offer>/. On an Xbox the
installer copies them to E:\\TDATA\\<title>\\$c\\ and signs each pack's
ContentMeta.xbx for that console. This does the same for the recompiled game:

  1. reads the disc images with recompose's tools.xiso (nothing is unpacked
     except the four games' packs; other games', such as Dancing Stage
     Unleashed's, are skipped)
  2. copies each pack into the game's E: drive -- game/TDATA/<title>/$c/, or
     the hdd_dir setting's folder when one is set. A pack that is already
     there in full is kept; one left half copied is copied again
  3. signs each ContentMeta.xbx with the console the game runs as: its HDD
     key, from the console backup recompose finds (xboxbackup/ beside the
     game folder, console_dir, or console/ in the per-user folder), else the
     made-up console's key of all zeros

The game checks a pack before it lists its songs (XAPI, from the title's own
code): bytes 0-19 of ContentMeta.xbx must be

    HMAC-SHA1(K, file[0x14 : header size])     header size at 0x18
    K = HMAC-SHA1(HDD key, title ID as 4 little-endian bytes)

with the pack's own title (at 0x24; the one XMountAlternateTitle checks a
mounted title's packs with), and a pack that fails is skipped without a word. A pack installed with
one key and played with another is skipped the same way: run --resign (the
window's "Sign again") after adding a console backup, or removing one.

Nothing is downloaded, nothing is written inside recompose or rom/, and the
packs stay in game/ (or hdd_dir), which git ignores. Use your own copies of
the discs.
"""

import argparse
import hashlib
import hmac
import os
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TITLE_ID = 0x4B4E0037
# Whose packs the game lists: its own (T:\\) and those of its three alternate
# titles. Title ID -> name.
PACK_TITLES = {0x4B4E0019: "DDR Ultramix", 0x4B4E0021: "DDR Ultramix 2",
               0x4B4E0029: "DDR Ultramix 3", TITLE_ID: "DDR Ultramix 4"}
META = "ContentMeta.xbx"    # in lower case on the second and third discs
WINDOWS = os.name == "nt"


class InstallError(Exception):
    pass


def fail(text):
    raise InstallError(text)


# Where the steps report: print on the command line, the window's log in it.
say = print


# ---------------------------------------------------------------- settings

def settings_file():
    """The game's settings file, as recompose names it (recomp_settings_path)."""
    env = os.environ.get("RECOMP_DISPLAY_CONFIG")
    if env:
        return Path(env)
    if WINDOWS:
        base = os.environ.get("APPDATA")
    elif sys.platform == "darwin":
        base = str(Path.home() / "Library" / "Application Support")
    else:
        base = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(base) / "xboxrecomp" / "titles" / f"{TITLE_ID:08X}.conf" if base else None


def setting(env_name, key):
    """The environment variable, else the settings file's `key = value`."""
    v = os.environ.get(env_name)
    if v:
        return v
    path = settings_file()
    if path and path.is_file():
        for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
            line = line.strip()
            if line.startswith("#") or "=" not in line:
                continue
            k, _, val = line.partition("=")
            if k.strip() == key:
                return val.strip().strip('"')
    return None


def user_dir():
    """recompose's per-user folder (recomp_config_user_dir)."""
    if WINDOWS:
        base = os.environ.get("LOCALAPPDATA")
        return Path(base) / "xboxrecomp" if base else None
    if sys.platform == "darwin":
        return Path.home() / "Library" / "Application Support" / "xboxrecomp"
    base = os.environ.get("XDG_DATA_HOME") or str(Path.home() / ".local" / "share")
    return Path(base) / "xboxrecomp"


def e_drive():
    """The game's E: drive: hdd_dir when set, else the game folder -- the
    repository's game/, or the one the game's first start made beside the
    executable (build/Release/game) when only that one exists."""
    v = setting("RECOMP_HDD_DIR", "hdd_dir")
    if v:
        return Path(v)
    for d in (ROOT / "game", ROOT / "build" / "Release" / "game", ROOT / "build" / "game"):
        if (d / "default.xbe").is_file():
            return d
    return ROOT / "game"


# ------------------------------------------------------------ the HDD key

def parse_key(text):
    hexd = "".join(c for c in text if c in "0123456789abcdefABCDEF")
    return bytes.fromhex(hexd) if len(hexd) == 32 else None


def key_from_file(path, name=None):
    """A 32-hex-digit key, alone or as `name = ...` (keys.ini, hd_key.txt)."""
    if not path.is_file():
        return None
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        if name:
            k, sep, v = line.partition("=")
            if not sep or k.strip() != name:
                continue
            line = v
        key = parse_key(line)
        if key:
            return key
    return None


def console_dir():
    """The console backup recompose would use (xbox_console_id.c find_dir):
    a folder holding a 256-byte eeprom.bin, or None for the made-up console."""
    v = setting("RECOMP_CONSOLE_DIR", "console_dir")
    if v:
        if v.lower() in ("off", "0"):
            return None
        cands = [Path(v)]
    else:
        cands = [ROOT / "xboxbackup"]
        if user_dir():
            cands.append(user_dir() / "console")
    for d in cands:
        eeprom = d / "eeprom.bin"
        if eeprom.is_file() and eeprom.stat().st_size == 256:
            return d
    return None


def hd_key(explicit):
    """The key the game runs with, and where it came from."""
    if explicit:
        key = parse_key(explicit)
        if not key:
            fail("--hd-key needs 32 hex digits")
        return key, "--hd-key"
    d = console_dir()
    if not d:
        return bytes(16), "the made-up console (no console backup found): all zeros"
    env = os.environ.get("RECOMP_XBOX_HD_KEY")
    if env and parse_key(env):
        return parse_key(env), "RECOMP_XBOX_HD_KEY"
    if user_dir():
        key = key_from_file(user_dir() / "keys.ini", "hd_key")
        if key:
            return key, f"keys.ini ({user_dir()})"
    key = key_from_file(d / "hddinfo.txt", "XboxHDKey")
    if key:
        return key, f"{d / 'hddinfo.txt'}"
    key = key_from_file(d / "hd_key.txt")
    if key:
        return key, f"{d / 'hd_key.txt'}"
    say(f"  warning: the console backup in {d} has no HDD key (hddinfo.txt or hd_key.txt);\n"
        "  the game then runs with zeros, so the packs are signed with zeros")
    return bytes(16), "zeros (the console backup has no HDD key)"


# ---------------------------------------------------------------- signing

def signature(meta, key):
    hsize = struct.unpack_from("<I", meta, 0x18)[0]
    title = struct.unpack_from("<I", meta, 0x24)[0]
    k = hmac.new(key, struct.pack("<I", title), hashlib.sha1).digest()
    return hmac.new(k, bytes(meta[0x14:hsize]), hashlib.sha1).digest()


def check_meta(meta, where):
    if len(meta) < 0x88 or meta[0x14:0x18] != b"XCSF":
        fail(f"{where} is not a ContentMeta.xbx (no XCSF header)")
    hsize = struct.unpack_from("<I", meta, 0x18)[0]
    if not 0x88 <= hsize <= len(meta):
        fail(f"{where}: header size 0x{hsize:X} does not fit the file")


def meta_file(pack):
    """The pack's ContentMeta.xbx, however its name is written, or None."""
    return next((p for p in pack.iterdir() if p.name.lower() == META.lower()), None)


def sign_pack(pack, key):
    """Sign the pack's ContentMeta.xbx in place. True when it changed."""
    path = meta_file(pack)
    meta = bytearray(path.read_bytes())
    check_meta(meta, path)
    sig = signature(meta, key)
    if meta[:20] == sig:
        return False
    meta[:20] = sig
    path.write_bytes(meta)
    return True


def pack_songs(pack):
    """The song folders of a pack. A song pack has an sp<number>.list; the
    dancer pack of Ultramix 2 has a .mlst instead, and no songs."""
    if not any(p.suffix.lower() == ".list" for p in pack.iterdir()):
        return []
    return sorted(p.name for p in pack.iterdir() if p.is_dir())


def pack_contents(pack):
    """What a pack holds, in words."""
    songs = pack_songs(pack)
    if songs:
        return "songs " + " ".join(songs)
    dancers = sorted(p.stem for p in pack.glob("*/*.unlock"))
    return "dancers " + " ".join(dancers) if dancers else "no songs"


def installed_packs(content):
    return sorted(p for p in content.iterdir()
                  if p.is_dir() and meta_file(p)) if content.is_dir() else []


def all_installed_packs(drive):
    """The installed packs of every title the game lists, in the order the
    game reads them: the alternate titles', then its own."""
    return [p for t in sorted(PACK_TITLES) for p in installed_packs(content_dir(drive, t))]


def pack_game(pack):
    """The name of the game a pack folder (<title><offer>) belongs to."""
    try:
        return PACK_TITLES.get(int(pack.name[:8], 16), pack.name[:8])
    except ValueError:
        return pack.name[:8]


def pack_signed(pack, key):
    meta = meta_file(pack).read_bytes()
    return meta[:20] == signature(meta, key)


def content_dir(drive, title=TITLE_ID):
    return Path(drive) / "TDATA" / f"{title:08x}" / "$c"


# ------------------------------------------------------------------ steps

def find_recompose(explicit):
    rc = Path(explicit or os.environ.get("RECOMPOSE_DIR") or ROOT / "recompose").resolve()
    if not (rc / "tools" / "xiso" / "xdvdfs.py").is_file():
        fail(f"recompose was not found at {rc} (its tools.xiso reads the disc image). "
             "Pass --recompose or set RECOMPOSE_DIR.")
    return rc


def disc_packs(disc, iso, drive, key, force):
    """The packs to copy from one open disc image: a list of (folder name,
    title, source, destination, files). Packs already in place are signed."""
    from tools.xiso.xdvdfs import XisoError

    try:
        offers = [e for e in disc.listdir("content/$c") if e.is_dir]
    except XisoError:
        fail(f"{iso.name} has no content/$c folder: not a DDR Ultramix DLC installer disc")
    prefixes = {f"{t:08x}": t for t in PACK_TITLES}
    ours = [e for e in offers if e.name[:8].lower() in prefixes]
    if not ours:
        fail(f"{iso.name} holds no packs for DDR Ultramix or Ultramix 2, 3 or 4 "
             f"(content/$c/{' or '.join(p + '...' for p in prefixes)}).")
    skipped = sorted({e.name[:8].upper() for e in offers if e not in ours})
    if skipped:
        say(f"  packs of other games skipped (title {', '.join(skipped)})")

    jobs = []
    for offer in sorted(ours, key=lambda e: e.name.lower()):
        src = f"content/$c/{offer.name}"
        meta_entry = disc.find(META, src)
        if not meta_entry:
            say(f"  {offer.name}: no {META} on the disc; skipped")
            continue
        meta = bytearray(disc.read(meta_entry))
        check_meta(meta, f"{src}/{META}")
        title = struct.unpack_from("<I", meta, 0x24)[0]
        if title != prefixes[offer.name[:8].lower()]:
            say(f"  {offer.name}: its {META} is for title {title:08X}, "
                "not the folder's; skipped")
            continue
        dest = content_dir(drive, title) / offer.name.lower()
        files = [(dirpath[len(src):].strip("/"), entry) for dirpath, entry in disc.walk(src)
                 if entry.name.lower() != "thumbs.db"]   # Windows' thumbnail cache
        if dest.exists() and not force:
            if all((dest / rel / e.name).is_file() and (dest / rel / e.name).stat().st_size == e.size
                   for rel, e in files):
                changed = sign_pack(dest, key)
                say(f"  {offer.name}: already installed{' (signed again)' if changed else ''}")
                continue
            say(f"  {offer.name}: installed, but not all of it; copying it again")
        jobs.append((offer.name, title, dest, files))
    return jobs


def install(isos, recompose, drive, key, force, progress=None):
    """Copy and sign the packs of the disc images `isos` into the E: drive
    `drive`. Every disc is read before anything is copied, so a wrong one
    stops here. progress(done, total) is called as files are copied. Returns
    the number of packs copied."""
    if str(recompose) not in sys.path:
        sys.path.insert(0, str(recompose))
    from tools.xiso.xdvdfs import Xiso, XisoError

    discs = []
    try:
        plan = []
        for iso in map(Path, isos):
            say(f"{iso.name}")
            try:
                discs.append(Xiso(str(iso)))
                plan.append((discs[-1], disc_packs(discs[-1], iso, drive, key, force)))
            except (OSError, XisoError) as e:
                fail(f"could not read {iso} as an Xbox disc image: {e}")

        total = sum(entry.size for _, jobs in plan for job in jobs for _, entry in job[3])
        done = copied = 0
        if progress:
            progress(0, total)
        for disc, jobs in plan:
            for name, title, dest, files in jobs:
                for rel, entry in files:
                    disc.extract(entry, str(dest / rel / entry.name))
                    done += entry.size
                    if progress:
                        progress(done, total)
                sign_pack(dest, key)
                copied += 1
                say(f"  {name} ({PACK_TITLES[title]}): {len(files)} files, {pack_contents(dest)}")
    finally:
        for disc in discs:
            disc.close()
    return copied


def resign(drive, key):
    for pack in all_installed_packs(drive):
        changed = sign_pack(pack, key)
        say(f"  {pack.name}: {'signed' if changed else 'already signed for this key'}")


# ---------------------------------------------------------------- the window

def gui():
    import queue
    import threading
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk

    global say
    events = queue.Queue()

    def to_log(*parts, **_):
        events.put(("log", " ".join(str(p) for p in parts)))

    say = to_log

    root = tk.Tk()
    root.title("DDR Ultramix 4 - install downloadable songs")
    root.minsize(640, 520)
    pad = {"padx": 10, "pady": 4}

    try:
        key, key_source = hd_key(None)
    except InstallError as e:
        messagebox.showerror("DDR Ultramix 4", str(e))
        return

    ttk.Label(root, wraplength=620, justify="left", text=(
        "Add your copies of the DLC installer disc images: one, or several at once. "
        "Their song packs for DDR Ultramix and Ultramix 2, 3 and 4 (this game plays all "
        "four) are copied to the game's E: drive and signed for the console the game runs "
        "as, so the songs appear in the game's song lists from its next start.")).grid(row=0, column=0, columnspan=3, sticky="w", **pad)

    isos = []
    drive_var = tk.StringVar(value=str(e_drive()))

    ttk.Label(root, text="Disc images").grid(row=1, column=0, sticky="nw", **pad)
    iso_list = tk.Listbox(root, height=4, selectmode="extended", activestyle="none")
    iso_list.grid(row=1, column=1, sticky="ew", **pad)
    iso_buttons = ttk.Frame(root)
    iso_buttons.grid(row=1, column=2, sticky="n", **pad)

    def pick_isos():
        for p in filedialog.askopenfilenames(
                parent=root, title="Choose the DLC installer disc images (Ctrl+click for several)",
                filetypes=[("Xbox disc images", "*.iso *.xiso"), ("All files", "*.*")]):
            if Path(p) not in isos:
                isos.append(Path(p))
                iso_list.insert("end", Path(p).name)

    def drop_isos():
        for i in reversed(iso_list.curselection()):
            iso_list.delete(i)
            del isos[i]

    ttk.Button(iso_buttons, text="Add...", command=pick_isos).pack(fill="x")
    ttk.Button(iso_buttons, text="Remove", command=drop_isos).pack(fill="x", pady=4)

    ttk.Label(root, text="Game folder (E: drive)").grid(row=2, column=0, sticky="w", **pad)
    ttk.Entry(root, textvariable=drive_var).grid(row=2, column=1, sticky="ew", **pad)

    def pick_drive():
        p = filedialog.askdirectory(parent=root, title="Choose the game folder (the one with default.xbe)",
                                    initialdir=drive_var.get() or str(ROOT))
        if p:
            drive_var.set(p)
            refresh()

    ttk.Button(root, text="Browse...", command=pick_drive).grid(row=2, column=2, **pad)

    ttk.Label(root, text="Signed for").grid(row=3, column=0, sticky="w", **pad)
    ttk.Label(root, text=key_source, wraplength=480, justify="left").grid(
        row=3, column=1, columnspan=2, sticky="w", **pad)

    buttons = ttk.Frame(root)
    buttons.grid(row=4, column=0, columnspan=3, sticky="ew", **pad)
    install_btn = ttk.Button(buttons, text="Install")
    install_btn.pack(side="left")
    resign_btn = ttk.Button(buttons, text="Sign again")
    resign_btn.pack(side="left", padx=8)
    bar = ttk.Progressbar(buttons, mode="determinate", maximum=1000)
    bar.pack(side="left", fill="x", expand=True, padx=8)

    ttk.Label(root, text="Installed packs").grid(row=5, column=0, columnspan=3, sticky="w", **pad)
    table = ttk.Treeview(root, columns=("game", "songs", "state"), height=6)
    table.heading("#0", text="Pack")
    table.heading("game", text="From")
    table.heading("songs", text="Contents")
    table.heading("state", text="Signed for this console")
    table.column("#0", width=170, stretch=False)
    table.column("game", width=110, stretch=False)
    table.column("songs", width=240)
    table.column("state", width=150, stretch=False)
    table.grid(row=6, column=0, columnspan=3, sticky="nsew", **pad)

    log = tk.Text(root, height=8, wrap="word", state="disabled", font="TkDefaultFont")
    log.grid(row=7, column=0, columnspan=3, sticky="nsew", **pad)

    ttk.Button(root, text="Close", command=root.destroy).grid(row=8, column=2, sticky="e", **pad)
    root.columnconfigure(1, weight=1)
    root.rowconfigure(6, weight=1)
    root.rowconfigure(7, weight=1)

    def write(text):
        log.configure(state="normal")
        log.insert("end", text + "\n")
        log.see("end")
        log.configure(state="disabled")

    def refresh():
        table.delete(*table.get_children())
        for pack in all_installed_packs(drive_var.get()):
            try:
                state = "yes" if pack_signed(pack, key) else "no (Sign again)"
            except (OSError, struct.error):
                state = "unreadable"
            table.insert("", "end", text=pack.name,
                         values=(pack_game(pack), pack_contents(pack), state))

    def busy(on):
        for b in (install_btn, resign_btn):
            b.configure(state="disabled" if on else "normal")

    def run(job):
        busy(True)

        def work():
            try:
                job()
                events.put(("ok", None))
            except InstallError as e:
                events.put(("error", str(e)))
            except Exception as e:          # an unexpected failure: shown, not lost
                events.put(("error", f"{type(e).__name__}: {e}"))

        threading.Thread(target=work, daemon=True).start()

    def drive_ok():
        drive = Path(drive_var.get())
        if not drive.is_dir():
            messagebox.showerror("DDR Ultramix 4", f"{drive} is not a folder.", parent=root)
            return None
        if not (drive / "default.xbe").is_file() and not (drive / "TDATA").is_dir():
            if not messagebox.askyesno(
                    "DDR Ultramix 4",
                    f"{drive} has no default.xbe, so it does not look like the game folder.\n\n"
                    "Install there anyway?", parent=root):
                return None
        return drive

    def do_install():
        if not isos:
            messagebox.showerror("DDR Ultramix 4", "Add a disc image first.", parent=root)
            return
        chosen = list(isos)
        drive = drive_ok()
        if not drive:
            return
        try:
            recompose = find_recompose(None)
        except InstallError as e:
            messagebox.showerror("DDR Ultramix 4", str(e), parent=root)
            return
        write(f"Installing to {drive}")

        def job():
            n = install(chosen, recompose, drive, key, False,
                        progress=lambda d, t: events.put(("progress", (d, t))))
            events.put(("log", f"{n} pack(s) copied. The songs are in the game's song lists "
                               "from its next start."))

        run(job)

    def do_resign():
        drive = drive_ok()
        if not drive:
            return
        write(f"Signing the packs in {drive} again")
        run(lambda: resign(drive, key))

    install_btn.configure(command=do_install)
    resign_btn.configure(command=do_resign)

    def poll():
        try:
            while True:
                kind, data = events.get_nowait()
                if kind == "log":
                    write(data)
                elif kind == "progress":
                    d, t = data
                    bar["value"] = 1000 * d / t if t else 1000
                elif kind == "ok":
                    busy(False)
                    bar["value"] = 1000
                    refresh()
                elif kind == "error":
                    busy(False)
                    refresh()
                    write("error: " + data)
                    messagebox.showerror("DDR Ultramix 4", data, parent=root)
        except queue.Empty:
            pass
        root.after(100, poll)

    write(f"Signed for: {key_source}")
    refresh()
    poll()
    root.mainloop()


# ------------------------------------------------------------ command line

def main():
    if len(sys.argv) == 1:
        gui()
        return
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--iso", nargs="+", metavar="ISO", help="the DLC installer disc images, one or more")
    ap.add_argument("--resign", action="store_true",
                    help="sign the installed packs again (after adding or removing a console backup)")
    ap.add_argument("--list", action="store_true", help="list the installed packs and whether each is signed")
    ap.add_argument("--force", action="store_true", help="copy packs that are already installed again")
    ap.add_argument("--hd-key", help="sign with this HDD key (32 hex digits) instead of the one found")
    ap.add_argument("--recompose", help="another recompose checkout (default: recompose/, which scripts/build.py fetches)")
    args = ap.parse_args()
    if not (args.iso or args.resign or args.list):
        ap.error("give --iso, --resign or --list (or nothing, for the window)")

    try:
        drive = e_drive()
        key, source = hd_key(args.hd_key)
        print(f"E: drive   {drive}")
        print(f"HDD key    {source}")

        if args.iso:
            for iso in args.iso:
                if not Path(iso).is_file():
                    fail(f"{iso} was not found")
            if not (drive / "default.xbe").is_file() and not setting("RECOMP_HDD_DIR", "hdd_dir"):
                fail(f"{drive} has no default.xbe: run scripts/build.py first, so the game is in place")
            print()
            install(args.iso, find_recompose(args.recompose), drive, key, args.force)
        elif args.resign:
            print()
            resign(drive, key)

        packs = all_installed_packs(drive)
        print(f"\n{len(packs)} pack(s) in {drive / 'TDATA'}")
        for pack in packs:
            ok = pack_signed(pack, key)
            print(f"  {pack.name}  {pack_game(pack)}  {'signed for this console' if ok else 'NOT signed for this console (--resign)'}"
                  f"  {pack_contents(pack)}")
        if args.iso and packs:
            print("\nThe songs are in the game's song lists from its next start.")
    except InstallError as e:
        print(f"\nerror: {e}", file=sys.stderr, flush=True)
        sys.exit(1)


if __name__ == "__main__":
    main()
