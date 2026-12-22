# ddr-ultramix4-recomp

A static recompilation of the Xbox game *Dance Dance Revolution Ultramix 4* (USA, title ID
`4B4E0037`) to native code, built on
[recompose](https://github.com/Joshspeakman/recompose). This repository holds what is
specific to this game: its steering files, its hook sources, its notes, and
[patches/recompose-ddr.patch](patches/recompose-ddr.patch), the changes made to recompose
for this game. recompose itself is not in the repository: the build fetches it into
`recompose/` the first time, at a fixed version, with the libraries it uses, and applies
the patch. The repository contains no game code or data: you build the game from your
own disc.

## Installation

Windows 10 or 11 (64-bit) is what this is built and tested on. Linux has a build script
but is untested.

### 1. Install the tools

- **Visual Studio 2022 or newer**, or its free **Build Tools**, with the workload
  "Desktop development with C++". It includes CMake, which the build finds by itself.
  Optional, for a faster game (Ultramix 2 ran about a fifth faster
  with it): the components "C++ Clang Compiler
  for Windows" and "MSBuild support for LLVM (clang-cl) toolset". The build uses them when
  they are there (`--msvc` builds with Microsoft's compiler anyway). If you have built the
  game before, delete `build\CMakeCache.txt` and `build\CMakeFiles` first.
- **Python 3.10 or newer** from [python.org](https://www.python.org/), then the
  disassembler the recompiler uses:

  ```
  py -3 -m pip install capstone
  ```

- **Git** ([Git for Windows](https://git-scm.com/download/win) on Windows), to get this
  repository and, during the first build, recompose.

### 2. Choose the folder

Keep the path of this project's folder short (under 90 characters, such as
`C:\ddr-ultramix4-recomp`): a deeper folder takes the build's own files past Windows'
260-character path limit.

### 3. Add your disc image

Put your own disc image in `rom/`, as `rom/game.iso` or under any name ending in `.iso`
as long as it is the only one (see [rom/README.md](rom/README.md)). The build checks that
it is the right disc and region before using it.

### 4. Build

Double-click `build-desktop.cmd` (Windows), or run `sh build-desktop.sh` (Linux). Both
run `scripts/build.py`, which extracts the disc, recompiles the game to C, and compiles it.
It takes a few minutes. When it asks whether to download DXC, see step 6.
It uses half of your processor's cores and stays off the first one, so the PC stays
usable meanwhile; `py -3 scripts/build.py --jobs 8` runs 8 compilers at once instead.

The first build also downloads recompose (about 50 MB) from its GitHub repository into
`recompose/`, with the libraries it builds with (SDL, the Vulkan headers and others),
and applies this game's patch to it. That needs an internet connection once; later
builds use the copy that is there. When a newer version of this repository changes the
patch, the next build applies the new one by itself. To fetch recompose without
building, run `py -3 scripts/get_recompose.py`.

The program is `build\Release\ddr_ultramix4_recomp.exe` (`build/ddr_ultramix4_recomp` on
Linux). It finds the game in `game/` beside the project.

### 5. Play: the launcher

Double-click **`launch-desktop.cmd`** (Windows), or run `sh launch-desktop.sh` (Linux;
needs Python's Tk, `python3-tk` on Debian and Ubuntu). It shows whether the game is
built, where its files are and how many downloadable song packs are installed, and has
buttons to **Play**, **Install downloadable songs** and **Build** (again). You can also
start `build\Release\ddr_ultramix4_recomp.exe` directly.

The launcher also sets what the game's **Xbox LIVE > New Account** choice does. Xbox Live
is not available, so by default it restarts the game; **Choose a program...** makes it
start a program of your choosing instead. The same setting (`new_account_app`) is in the
in-game menu's Emulation tab.

**The first start** shows a welcome over the game with two presets, **Original Game**
(as on the console) and **Modern PC**, or keeps your current settings. Press **Esc** or
**F1** at any time for the options menu, where every setting can be changed later.

If the program cannot find the game's files (when it has been moved away from this
folder, for example), it first asks where they are:
- **Choose a disc image...**: your `.iso`. It is checked, and its files are copied into a
  `game` folder beside the program (about 3 GB).
- **Choose a game folder...**: a folder that already has them (the one with
  `default.xbe`, or the folder above it). It is checked and remembered (`game_dir` in the
  settings file), and used where it is.

### 6. The Vulkan renderer (optional): Microsoft's DXC

The game draws with **Direct3D 11** out of the box. The **Vulkan** renderer also needs
Microsoft's DXC shader compiler, which is not in this repository (it is Microsoft's,
under its own licences, and 74 MB unpacked).

**Automatically.** When DXC is missing, `build-desktop.cmd` asks:

```
Download DXC? [Y/n]
```

Answer **Y** and it downloads the official release from Microsoft's GitHub page
(32.5 MB), refuses it unless its SHA-256 checksum matches, unpacks it into
`recompose/third_party/dxc` and builds the Vulkan renderer too. To do the same on its
own, then build again:

```
py -3 scripts\get_dxc.py
```

`scripts/build.py --vulkan` fetches it without asking; `--no-vulkan` never asks.

**By hand (Windows).**
1. Download `dxc_2026_11_26.zip` from DXC's release page,
   [v1.10.2611](https://github.com/microsoft/DirectXShaderCompiler/releases/tag/v1.10.2611).
2. Either let the script check and unpack it:

   ```
   py -3 scripts\get_dxc.py --zip "C:\path\to\dxc_2026_11_26.zip"
   ```

   or unzip it yourself into `recompose\third_party\dxc`, so that these two files exist:

   ```
   recompose\third_party\dxc\inc\dxcapi.h
   recompose\third_party\dxc\bin\x64\dxcompiler.dll
   ```

3. Build again (`build-desktop.cmd`). It sees DXC and builds the Vulkan renderer, and
   copies `dxcompiler.dll` beside the program.

The release this was tested with is v1.10.2611: `dxc_2026_11_26.zip`, 32,522,444 bytes,
SHA-256 `c3a3a2ae487b80907671eb2b141749a875fe316f50de228d1bf20eb96374f113`. The script
accepts only that file; a newer release unzipped by hand should also work, but is
untested.

**By hand (Linux).** `python3 scripts/get_dxc.py` runs
`recompose/tools/linux/fetch_dxc.sh`, which unpacks Microsoft's Linux release
(`linux_dxc_*.tar.gz` from the same release page) into `recompose/third_party/dxc`
(`include/dxc/`, `lib/`). A Vulkan SDK with `VULKAN_SDK` set also works.

Then choose **Vulkan** as the renderer in the game's options menu (or set
`renderer = vulkan` in its settings file, `%APPDATA%/xboxrecomp/titles/4B4E0037.conf` on
Windows). A build without the Vulkan renderer says so and uses Direct3D 11.

### 7. Downloadable songs (optional)

Ultramix 4 plays the Xbox Live song packs of all four Ultramix games. If you have the DLC
installer disc images ("DDRU1 & DSU1", "DDRU2 & DSU2", "DDRU3 & DSU3" and "DDRU4 DLC
Installer"), press **Install downloadable songs** in the launcher (or double-click
`scripts/install_dlc.pyw`), press **Add...**, choose one image or several at once
(Ctrl+click), and press **Install**. It copies the Ultramix packs into the game's drive
and skips other games' packs. The songs are in the game from its next start. The four
discs hold 20 packs: 88 songs, and two dancers for Ultramix 2. With "Fast loading" on,
"Loading Song Packs" takes about 2 seconds with all of them.

From a terminal: `py -3 scripts/install_dlc.py --iso "first.iso" "second.iso"`, and
`--list` shows what is installed.

## Known mistakes in the original game

These are on the disc itself and are left as they are.

- **Challenge Mode, Catastrophic 5** ("CLASSIC PARTY"): the screen says "Get more than 100
  of each: PERFECT, GREAT, and GOOD", but the game asks for **70 of each**. 100 of each
  would be impossible: the mission has 245 steps. A jump counts once towards the goal,
  though it adds 2 to the combo, which is why the combo reaches 282. To correct the text
  yourself, see section 5.5 of [CLAUDE.md](CLAUDE.md).

## Legal

This project contains no part of the game. You need your own copy of the disc to build
it. Never commit or share game images or anything extracted from them: `rom/`, `game/`
and `build/` are ignored by git for that reason.

## Licenses

- **This repository** is under the GNU General Public License, version 3 (GPL-3.0):
  see [LICENSE](LICENSE). That includes its patch to recompose,
  `patches/recompose-ddr.patch`.
- **recompose** is also under GPL-3.0. Once fetched, see `recompose/LICENSE` and, for
  the code and libraries it includes, `recompose/NOTICE`.
- The third-party libraries the build fetches into `recompose/third_party/` keep their
  own licences, in their folders: SDL (zlib), Vulkan-Headers (Apache-2.0 / MIT), volk
  (MIT), VulkanMemoryAllocator (MIT), XbSymbolDatabase (MIT), libsamplerate
  (BSD-2-Clause), miniupnp (BSD-3-Clause), Dear ImGui (MIT) and stb (MIT / public
  domain).
- **DXC** is not included. When fetched it is Microsoft's, under the licences that come
  with it (`LICENSE-MS.txt`, `LICENSE-LLVM.txt`, `LICENCE-MIT.txt` in
  `recompose/third_party/dxc`).
