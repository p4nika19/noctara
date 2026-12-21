# Noctara

Noctara is a native SoundCloud desktop client written in C++23 and Qt 6 Quick. It uses glass surfaces over a backdrop taken from the cover art, comes with two themes (Midnight and Frost), and runs with GPU acceleration or a full software fallback. The UI is localized in English and Russian.

<img width="1920" height="1080" alt="изображение" src="https://github.com/user-attachments/assets/5447bfb9-f514-4cc3-ab29-2fc071356e09" />

| Frost (Light Theme) | Now Playing | Glass & Appearance Customization |
|:---:|:---:|:---:|
| <img width="1920" height="1080" alt="изображение" src="https://github.com/user-attachments/assets/17ff46f2-8e18-438d-aac1-132d59e0c395"/> | <img width="1512" height="1080" alt="изображение" src="https://github.com/user-attachments/assets/cb1dedbb-ff10-47a2-a380-2be6078feea9" /> | <img width="1553" height="980" alt="изображение" src="https://github.com/user-attachments/assets/9522dad5-8b96-48a7-b1d6-27bea72fe009" /> |

> [!NOTE]
> **Geo-blocked regions & proxy recommendation**
>
> Если вы сидите с российского IP или IP любой другой страны с геоблоками, клиент получает треки с помощью обращений к официальным API SoundCloud и **НЕ** обходит геоблокировки по умолчанию. Советую приобрести или снять прокси — это недорого и просто. Соответствующие настройки уже есть в самом клиенте, и тогда все треки будут загружаться корректно.
>
> <details>
> <summary><b>English translation</b></summary>
>
> If you are connecting from a Russian IP or any other geo-blocked country, note that Noctara fetches tracks directly through the official SoundCloud API and does **not** bypass geo-blocks by default. We recommend buying or renting a proxy — it's inexpensive and easy to set up. Proxy settings are built right into the client so all tracks will load properly.
>
> </details>

## Install

Paste this into a terminal:

```sh
curl -fsSL https://raw.githubusercontent.com/p4nika19/noctara/main/get.sh | bash
```

It fetches the sources into `~/.cache/noctara-source`, offers to install the build dependencies with your package
manager (pacman, dnf, zypper, apt, xbps, apk; Gentoo gets the `emerge` line to run), builds Noctara for your CPU and
installs it for your user into `~/.local` (app menu entry included). Nothing runs as root except the package
installation (and copying the files for `--system`). Building takes a few minutes.

- **Update:** run the same line again. When Noctara is installed, the installer asks whether to update it, remove it
  or leave.
- **Uninstall:** `~/.local/lib/noctara/uninstall.sh` (it asks whether to keep your settings, cache and sign-in;
  `--purge` deletes them, `--keep` keeps them).
- **Options** go after `bash -s --`: `--system` (into `/usr/local` for every user), `--prefix DIR`, `--update`,
  `--uninstall [--purge]`, `--yes` (no questions), `--no-deps`. From a checkout, `./install.sh --help` and
  `./uninstall.sh --help` list the same.
- **Needs** x86_64 and a current toolchain: Qt 6.12 or newer, clang 19 or newer with GCC 14's C++ library, xmake 3
  (installed into `~/.local/bin` with your consent when the repositories lack it) and the libraries below. Today
  that is Arch and its derivatives (EndeavourOS, CachyOS), openSUSE Tumbleweed, Fedora rawhide and Gentoo; Fedora 44,
  Debian sid, Manjaro stable, Alpine edge and Void ship Qt 6.11 and older releases older still. The installer checks
  everything first and says what is missing. Protected (Go+) tracks also need glibc.

### macOS (Apple Silicon)

Noctara supports macOS 14+ on Apple Silicon (`arm64`) with Metal rendering, macOS Keychain storage, Control Center / Now Playing media keys, and self-installing protected (Go+) playback.

Download `Noctara-*-macos-arm64.dmg` from [CI artifacts](https://github.com/p4nika19/noctara/actions) (use latest successful build with green icon), drag **Noctara.app** into `/Applications`, and see the note below before launching it the first time.

<details>
<summary>First launch on macOS (Gatekeeper / ad-hoc signature note)</summary>

Noctara is ad-hoc signed rather than notarized with a paid Apple Developer ID certificate. When downloaded from the internet, macOS Gatekeeper marks the app with a quarantine attribute and refuses to open it ("Noctara is damaged and can't be opened").

To allow launching after copying `Noctara.app` to `/Applications`, clear the quarantine attribute once in Terminal:

```sh
xattr -cr /Applications/Noctara.app
```

Because ad-hoc signatures change between builds, macOS Keychain may ask you to re-approve Noctara's access to saved credentials after updating to a new version. To import a SoundCloud session from Chrome or another browser on macOS, grant Noctara **Full Disk Access** (*System Settings → Privacy & Security → Full Disk Access*) and restart it (or paste your OAuth token manually).

</details>

To build from source on Apple Silicon (with Xcode Command Line Tools, Homebrew, and Qt 6.12 installed):

```sh
brew install xmake pkg-config tomlplusplus curl libarchive openssl@3 sqlite simdjson taglib xxhash ffmpeg librsvg
BREW="$(brew --prefix)"
export CPATH="$BREW/include"
export PKG_CONFIG_PATH="$BREW/opt/curl/lib/pkgconfig:$BREW/opt/openssl@3/lib/pkgconfig:$BREW/opt/sqlite/lib/pkgconfig:$BREW/opt/libarchive/lib/pkgconfig:$BREW/lib/pkgconfig"
xmake f -p macosx -a arm64 -m release --qt=/path/to/Qt/6.12.x/macos
xmake
bash scripts/package-macos.sh build/noctara "" build/dist /path/to/Qt/6.12.x/macos
```

## Performance and resource usage

Measured on a release build (Qt 6.12.1, Linux 7.3, Wayland 120 Hz, Intel Core Ultra 9 285H, Intel Arc Pro 130T/140T iGPU, Vulkan) in isolated profiles. Memory is reported as **PSS** (actual physical share, without double-counting shared system/Qt/Chromium libraries) alongside **RSS**.

| Scenario | Startup (first frame) | Memory (PSS / RSS) | CPU (idle) |
|---|---|---|---|
| GPU (Vulkan), static scene / battery saver | ~250–305 ms | **151 MiB** / 201 MiB | **0.0%** (0 fps) |
| GPU (Vulkan), animated backdrop drift | ~247 ms | **152 MiB** / 201 MiB | **3.6%** (~24 fps) |
| GPU (Vulkan), all 8 pages visited | ~315 ms | **295 MiB** / 346 MiB | **0.0%** (settled) |
| Software renderer (`--gpu=off`) | ~558 ms | **155 MiB** / 212 MiB | **0.0%** (0 fps) |
| Protected (DRM) helper (Electron 44.9 + Widevine) | 345 ms to `ready` | **206 MiB** / 476 MiB\* | 0% when unused |

\* The DRM helper starts only when playing a protected (Go+) track and exits automatically after 5 minutes idle (configurable down to 1 minute). Process monitors such as `btop` display per-process RSS, which counts shared Electron/Chromium libraries once per subprocess (~476 MiB summed across 6 processes vs ~206 MiB actual PSS).

**GPU glass overhead** (Intel Arc iGPU, Vulkan, High quality, 120 Hz):

| Glass mode | GPU frame time (p90) | Cost vs Solid |
|---|---|---|
| Solid (no blur) | 1.55 ms | — |
| Gaussian | 2.01 ms | +0.46 ms |
| Dual Kawase (Frosted) | 2.22 ms | +0.67 ms |
| Dual Kawase (Liquid Glass) | 2.24 ms | +0.69 ms |

**Hot paths (`noctara-bench`, release):** 50-track API page parse (`simdjson`) **81.9 µs** · 500-row model refresh **343 µs** · audio RAM cache hit **22.4 ns** · DNS cache hit **45.6 ns** · dark+light WCAG palette generation **85.7 µs** · 600 px cover accent analysis **1.23 ms** · 256 px CPU-blurred backdrop **838 µs** · full config parse **30.4 µs** · DRM IPC message decode **592 ns**. See [docs/performance.md](docs/performance.md) for full methodology and historical numbers.

## Dependencies

| Dependency | Tested version | Source |
|---|---|---|
| clang, mold, xmake | 23.1, 3.0, 3.1 | system |
| Qt 6 (Core, Gui, Qml, Quick, Svg, Concurrent, Test, ShaderTools, Linguist tools) | 6.12 | system |
| toml++ (header-only use) | 3.4 | system headers |
| libcurl (with TLS, HTTP/2, IPv6; HTTP/3 optional) | 8.23 | system, pkg-config |
| libproxy | 0.5 | system, pkg-config |
| libsecret | 0.21 | system, pkg-config |
| libpulse (Linux per-process visualizer tap for protected playback) | 17.0 | system, pkg-config |
| TagLib | 2.3 | system, pkg-config |
| xxHash | 0.8 | system, pkg-config |
| OpenSSL (cookie/secret encryption and mock TLS tests) | 3.6 | system, pkg-config |
| sqlite3 (read-only browser cookie snapshots) | 3.54 | system, pkg-config |
| libarchive (unpacking the protected player Noctara sets up) | 3.8 | system, pkg-config |
| doctest | 2.4.12 | xrepo (fetched automatically) |

Arch (everything needed to build, the same list CI installs):

```sh
pacman -S --needed clang mold xmake pkgconf \
    qt6-base qt6-declarative qt6-svg qt6-shadertools qt6-tools qt6-translations qt6-multimedia tomlplusplus \
    curl libarchive libproxy libpulse libsecret openssl sqlite simdjson taglib xxhash ffmpeg
```

`qt6-tools` provides `lrelease`/`lupdate` (translations) and `qt6-shadertools` provides `qsb` (shaders); without
them configuring stops with "… not found in the Qt installation".

Debian/Ubuntu: `clang mold xmake pkgconf qt6-base-dev qt6-base-dev-tools qt6-declarative-dev qt6-svg-dev
qt6-shadertools-dev qt6-shader-baker qt6-l10n-tools qt6-tools-dev qt6-multimedia-dev libtomlplusplus-dev
libcurl4-openssl-dev libarchive-dev libproxy-dev libpulse-dev libsecret-1-dev libssl-dev libsqlite3-dev libsimdjson-dev
libtag-dev libxxhash-dev libavformat-dev libavcodec-dev libavutil-dev libswresample-dev` (package names vary
between releases; the Arch list is the tested one).

The build fails early if libcurl lacks SSL, HTTP2 or IPv6. Native playback needs FFmpeg
(libavformat, libavcodec, libavutil, libswresample) and Qt Multimedia. Protected (DRM) tracks play in a castlabs Electron helper that Noctara downloads and sets up by itself
(pinned and verified, about 125 MB once); `xmake drm-helper` builds the same thing into `build/drm-helper` for
development (needs `curl` and `unzip`). See [docs/drm-helper.md](docs/drm-helper.md).

## Build and run

```sh
xmake f -m release --qt=/usr/lib/qt6   # or -m debug (ASan+UBSan), -m tsan
xmake                                  # builds the app; a copy is placed at build/noctara
xmake run noctara
```

Useful options: `--werror=y` (always on in release and CI), `--march=native`, `--lto=n`, `--sanitizers=n`.

## Tasks

| Task | Purpose |
|---|---|
| `xmake build -a && xmake run noctara-tests` | unit tests |
| `xmake smoke` | headless run of every page in software and GPU mode, both themes and both languages; fails on any warning |
| `xmake test-tsan` | unit tests under ThreadSanitizer, one process per suite (`xmake f -m tsan` first) |
| `xmake format [--check]`, `xmake lint` | clang-format, clang-tidy |
| `xmake i18n-update`, `xmake i18n-release`, `xmake i18n-check` | Qt Linguist workflow and CI completeness gate |
| `xmake docs-config [--check]` | regenerate or verify `docs/configuration.md` from the settings schema |
| `xmake drm-helper` | download (pinned, SHA-256 verified) and assemble the protected-playback helper in `build/drm-helper` |
| `xmake build noctara-bench` | hot-path benchmarks (run the release build; see [performance](docs/performance.md)) |
| `xmake f --trace=y` | compile in the trace layer: a Chrome trace JSON (`$NOCTARA_TRACE_FILE`) is written at exit |
| `xmake pgo`, `xmake package` | profile-guided build; release tarball with desktop file and icon in `build/dist` (`xmake f -m release` first) |

## Command line

```
noctara [--config <file>] [--print-config] [--reset-config] [--safe-mode] [--disable-gpu]
        [--set key=value ...] [--gpu=auto|on|off] [--graphics-api=auto|vulkan|opengl|metal]
        [--theme=system|dark|light] [--lang=system|en|ru]
```

Settings are layered with this precedence: defaults < `/etc/xdg/noctara/config.toml` < `~/.config/noctara/config.toml` < `NOCTARA_*` environment variables < command line. See [docs/configuration.md](docs/configuration.md).

## Documentation

[architecture](docs/architecture.md) · [design and tokens](docs/design.md) · [configuration](docs/configuration.md) · [GPU and fallbacks](docs/gpu.md) · [network](docs/network.md) · [caching](docs/caching.md) · [SoundCloud API](docs/api.md) · [authentication](docs/auth.md) · [playback](docs/playback.md) · [protected playback](docs/drm-helper.md) · [helper IPC](docs/ipc.md) · [themes](docs/themes.md) · [localization](docs/localization.md) · [performance](docs/performance.md)

## Licenses

Noctara is distributed under the [Mozilla Public License 2.0](LICENSE).

The bundled fonts (Manrope, Inter, JetBrains Mono) are under the SIL Open Font License 1.1, and the icons (Lucide) under the ISC License. The license texts are in `resources/` and in the app's About page. The protected-playback helper is castlabs Electron (MIT, with Chromium's licenses in its zip) and hls.js (Apache-2.0), downloaded by `xmake drm-helper`, not part of this repository.
