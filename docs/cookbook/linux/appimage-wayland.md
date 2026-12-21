# Fix AppImage on Wayland (EGL_BAD_PARAMETER)

If the Linux AppImage exits immediately with:

```text
Could not create default EGL display: EGL_BAD_PARAMETER. Aborting...
```

you are running a 0.4.x AppImage (the Tauri app): the bundle can load an older `libwayland-client` that breaks WebKit EGL init. Later AppImages ship without their own `libwayland-*`, so the host's copy always loads; update first.

## Quick workaround

```bash
LD_PRELOAD=/usr/lib/libwayland-client.so ./sumeru_*.AppImage
```

On Debian/Ubuntu multiarch layouts, try:

```bash
LD_PRELOAD=/usr/lib/x86_64-linux-gnu/libwayland-client.so.0 ./sumeru_*.AppImage
```

Or force X11/XWayland:

```bash
GDK_BACKEND=x11 ./sumeru_*.AppImage
```

## Alternatives

- Use the `.deb` / `.rpm` from the same release (they use the system libraries)
- Update to a release after 0.4.x (no bundled Wayland libraries)

## Hyprland + fractional scaling

AppImages still run under X11/XWayland. For crisp UI at 1.5× on Hyprland, use the wrapper in **AppImage on Hyprland** (Linux cookbook): `force_zero_scaling`, `GDK_SCALE=2`, `GDK_DPI_SCALE=0.75`, plus the WebKit/Wayland env vars above.
