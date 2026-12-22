# Install on Linux

From a [GitHub Release](https://github.com/PratyushChauhan/sumeru/releases), pick an **amd64/x64** asset that matches your machine (`uname -m`).

Needs glibc 2.35 or newer: Ubuntu 22.04+, Debian 12+, or a distro of the same age.

| Asset | How to use |
| --- | --- |
| `*_amd64.AppImage` | `chmod +x` and run |
| `*_amd64.deb` | `sudo apt install ./…` (Debian/Ubuntu; also installs WebKitGTK) |
| `*.x86_64.rpm` | `sudo rpm -i …` or distro equivalent |
| `sumeru-v*-linux-x64` | CLI and engine only (no UI): `chmod +x` and put on your `PATH` |

Skip `aarch64` / `.dmg` assets on x86_64 Linux.

## AppImage notes

- `EGL_BAD_PARAMETER` → **Fix AppImage on Wayland**
- Soft UI on Hyprland 1.5× → **AppImage on Hyprland**
