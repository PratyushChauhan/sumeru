# Linux desktop host (`sumeru-gui`)

The Linux app is the Svelte UI (`src/`, built to `dist/`) in a WebKitGTK window, hosted by a small
C++ program. App commands go to `sumeru engine` (the same JSON-lines engine the macOS app drives),
so the UI and the engine stay identical across platforms.

- `sumeru` with no command (or only flags like `--hidden`) execs the sibling `sumeru-gui`.
- The page gets `window.__sumeru.api(method, params)`: a promise of the command's result that
  rejects with the error message string. `src/lib/api.js` wraps it.
- Most calls are forwarded to `sumeru engine` over its stdin/stdout. If the engine exits, waiting
  calls fail and the next call starts a new one. The host answers these calls itself:
  `get_autostart`, `set_autostart`, `open_docs` and `window_minimize`, `window_toggle_maximize`,
  `window_close`, `window_drag` (the frameless title bar).
- Tray (libayatana-appindicator): Open and Quit. Middle click opens it, because trays don't send
  left clicks. Closing the window hides it, and `--hidden` starts in the tray.
- Quit closes the engine's stdin, so the engine stops the gateway and exits. The host exits once
  the engine has, or after 10 s.
- Autostart writes `$XDG_CONFIG_HOME/autostart/sumeru.desktop` (`Exec=<app> --hidden`), the
  entry the Tauri autostart plugin wrote. The app is the AppImage when running from one.
- Docs serve the built VitePress site on `http://127.0.0.1:7343/` and open it in the browser.

| File | What |
| --- | --- |
| `src/main.cpp` | entry, signals, resource paths |
| `src/host.{hpp,cpp}` | window, webview, `sumeru://` scheme, bridge, tray, quit |
| `src/engine_process.hpp` | `sumeru engine` child process (GSubprocess) |
| `src/engine_link.{hpp,cpp}` | engine pipe protocol (no I/O; unit-tested) |
| `src/files.{hpp,cpp}` | static files for dist/ and docs, autostart entry |
| `src/docs_server.cpp` | docs HTTP server (libsoup) |
| `src/gobj.hpp` | RAII and casts for GLib handles |

## Build, run, test

Packages: `libwebkit2gtk-4.1-dev libayatana-appindicator3-dev pkg-config` and the engine's
toolchain. `scripts/build-linux.sh` lists everything CI needs.

```sh
npm run build                                   # dist/
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build && ctest --test-dir build   # gui_test drives tests/fake_engine.py
build/engine/sumeru                             # the build tree runs like an install
SUMERU_GUI_URL=http://127.0.0.1:1420 build/engine/sumeru   # with `npm run dev` (hot reload)
```

`SUMERU_ENGINE=<path>` runs another engine binary. To check the bridge end to end inside the
webview, run `SUMERU_ENGINE=linux/tests/fake_engine.py
SUMERU_GUI_URL=file://$PWD/linux/tests/bridge.html build/engine/sumeru-gui`. Every line should
read PASS.

## Packages

`scripts/build-linux.sh` writes `.deb`, `.rpm` and an AppImage to `dist-linux/`. They need at least
the glibc of the machine that built them, so CI and releases build in `linux/Dockerfile`: Ubuntu
22.04 (glibc 2.35), clang 20, and libc++ and OpenSSL linked statically. The result runs on Ubuntu
22.04+, Debian 12+ and other distros with glibc 2.35 and WebKitGTK 4.1.

```sh
npm ci && npm run build && npm run docs:build
docker build -t sumeru-linux -f linux/Dockerfile cmake
docker run --rm -v "$PWD:/src" sumeru-linux
```

The app installs
to `/usr/lib/sumeru/` (`sumeru`, `sumeru-gui`, `dist/`, `docs/`), with `/usr/bin/sumeru` linking to
it, plus `sumeru.desktop` and hicolor icons.

The AppImage bundles WebKitGTK's helper processes. It rewrites their compiled-in `/usr` path to a
relative one, and AppRun starts the GUI from `$APPDIR/usr`. It leaves out `libwayland-*`, so the
host's copy loads: older bundled copies break WebKit's EGL on newer Wayland compositors. That
replaces the Tauri app's `LD_PRELOAD` re-exec. Like every AppImage, it expects the desktop's own
GL, X11/Wayland, fontconfig and harfbuzz.
