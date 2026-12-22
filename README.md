# Cutefish Corners

An ultra-lightweight display rounded-corner utility built specifically for **CutefishOS 1.0 (Wayland)**.

It splits the runtime into two tiny native binaries so memory stays near the OS floor:

1. **`cutefish-cornersd`** (`48 KB` stripped pure C daemon)
   - Runs automatically at login (`~/.config/autostart/cutefish-cornersd.desktop`).
   - Uses **only** `libwayland-client` and `libm` — zero Qt, GTK, Cairo, Skia, EGL, D-Bus, or background threads.
   - Creates **four `1 × 1` logical px parent surfaces** pinned to the extreme display corners (`cutefish_window_hints_v1`: `ABOVE_DOCK`, `skip_taskbar`, `set_shadow(0)`, `set_body_shape`, `set_placement_anchor`) with **child `64 × 64` `wl_subsurface`s** drawing the corner masks. Both parent and subsurface use empty input regions, and the `1 × 1` parent bounds ensure Cutefish's titlebar hit-testing (`frameAt`) never intercepts close/minimize/maximize buttons or window drags at any radius (`0–40 px`).
   - Implements Cutefish's **exact** cubic superellipse ("squircle") signed distance field and analytic `tangentCoverage()` anti-aliasing ported directly from `cutefish-compositor` (`rounded_clip.glsl` / `render/rounded_shape.h`):
     - Continuous corners: `extent = clamp(radius * 1.5, 0, halfSize)`, $|q_x|^3 + |q_y|^3 = 1$
     - Default radius: **`14 px`** (Cutefish's native `WindowVisualStyle::kRadius` / `Theme::windowRadius`)
   - Supports fractional scaling (`wp_fractional_scale_manager_v1` + `wp_viewporter`) and multi-monitor hotplug (`zxdg_output_manager_v1`).
   - Sleeps completely idle in `poll()` — **0.0% CPU**.

2. **`cutefish-corners`** (`72 KB` stripped C++ settings app)
   - Built directly with the system's native **`cutefish-toolkit`** (`Window`, `WindowHeader`, `Slider`, `Switch`, `Button`, `Label`, `Theme`).
   - Follows Cutefish dark/light mode, accent color, font settings, and window styling automatically.
   - Live corner preview, master enable switch, corner radius slider (`0–40 px`), quick presets (`0`, `10`, `14 Native`, `22`, `30`), squircle/circular toggle, and login autostart toggle.
   - Sends live updates over `$XDG_RUNTIME_DIR/cutefish-corners.sock` while dragging with zero surface remapping. Closing the window frees all UI memory immediately.

## Measured Memory Footprint (`cutefish-cornersd`)

On CutefishOS 1.0 (1920×1200 @ 1.25× fractional scale, 4 double-buffered `80×80` ARGB8888 corner masks):

| Metric | Value |
| --- | --- |
| Binary size | `48 KB` |
| Private Dirty (heap + stack) | `192 KB` |
| Shared corner buffers (`RssShmem`) | `224 KB` |
| Proportional Set Size (`PSS`) | `367 KB` |
| Resident Set Size (`VmRSS`) | `~2.5 MB` |
| Threads | `1` |
| Idle CPU | `0.0%` |

## Dependencies

- `gcc`, `g++`, `make`, `pkg-config`
- `wayland-scanner`, `libwayland-dev`, `wayland-protocols`
- `cutefish-toolkit` (headers + libs, included on CutefishOS 1.0)

## Build & Install

```bash
./install.sh
```

This builds both binaries, installs them to `~/.local/bin`, installs the launcher (`Display Corners`) to `~/.local/share/applications/cutefish-corners.desktop`, enables login autostart at `~/.config/autostart/cutefish-cornersd.desktop`, and starts `cutefish-cornersd`.

To uninstall:

```bash
./uninstall.sh
```

## Configuration

Stored at `~/.config/cutefish/corners.conf`:

```ini
[Corners]
Enabled=true
Radius=14.00
Continuous=true
```

### IPC Control Socket

The daemon listens on `$XDG_RUNTIME_DIR/cutefish-corners.sock` with a tiny line protocol:

```text
PING
GET
SET enabled=1 radius=18 continuous=1
APPLY enabled=1 radius=14 continuous=1
SAVE
RELOAD
QUIT
```

## Known Limitations

- **Super+Tab (Overview):** `cutefish-compositor`'s `OverviewController::advance()` unconditionally fades all `AboveDock` and `AlwaysOnTop` windows to `opacity = 0` while Overview is open. Unprivileged Wayland clients cannot place surfaces in higher shell layers (`Notification`, `Osd`, `Picker`, `Capture`), so corners fade out during Overview unless the compositor itself draws or exempts them.

## License

[MIT](LICENSE)
