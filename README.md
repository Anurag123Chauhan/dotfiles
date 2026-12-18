# dotfiles — Linux Mint XFCE "ricing"

Custom configs and code for my daily driver: Linux Mint 22.3, XFCE desktop,
Kitty + Zsh (Powerlevel10k), Picom (rounded corners), Plank dock, and a fully
custom C++ XFCE panel system (islands + popups) with a Python predecessor.

## Contents

| Path | What |
|---|---|
| `kitty/` | Kitty terminal config |
| `zsh/` | `.zshrc` + Powerlevel10k config |
| `gtk/` | Custom `gtk.css` (rounded-corner panel theme) + corner SVGs |
| `xfce/` | XFCE panel layout/launchers, xfconf settings, xfwm4, desktop |
| `picom/` | Picom config (local 10.2 build, see Scripts) |
| `plank/` | Plank dock config, Mocha themes, monochrome icon source (C) |
| `wireplumber/` | Audio rules: ALC256 internal-mic pin fix, XM5 music-only (no HFP auto-switch) |
| `systemd/user/` | User services: picom, plank-dock, panel islands, game performance, internal-mic fix |
| `autostart/` | Custom autostart entries (plank, quicklock, spotlight, panel islands/popups) |
| `scripts/` | `plank-dock`, `picom` wrapper, `silksong` game launcher, `fix-internal-mic.sh` |
| `quicklock/` | Lock-screen scripts + saver clock C source + xsecurelock auth patch (build binaries yourself) |
| `themes/` | Custom XFWM4 themes (Borderless, Charcoal Tasks) |
| `projects/xfce-panel-popups-cpp/` | **C++ panel islands + popups** (`src/`, `build.sh`, `popups.css`) — the panel stats island, launchers and all popup menus (wifi, bluetooth, battery, media, apps…). Build with `./build.sh` (needs the `sdk/` dev libraries — see below) |
| `projects/xfce-panel-popups/` | Original **Python** version of the panel popups (`islands.py`, `popups.py`) |
| `projects/spotlight/` | **Spotlight** app-launcher search (C++/GTK, own Makefile + CSS) |

## Excluded (third-party / large binaries)

Not included, install separately:

- **YAMIS** icon theme (`yet-another-monochrome-icon-set` by dirn) — `~/.local/share/icons/YAMIS`
- **Catppuccin Mocha** GTK themes — `~/.themes/catppuccin-*`
- **Picom 10.2** local build — `~/.local/opt/picom` (wrapper in `scripts/picom`)
- **Plank** local build — `~/.local/opt/plank` (wrapper in `scripts/plank-dock`)
- `xfce-panel-popups-cpp/sdk/` — vendored dev libraries/symlinks used by `build.sh`
  (from `libwnck-3-dev`, `libxfconf-0-dev`, `libnm-dev`, `libxapp-dev`, `libjson-glib-dev` + system runtimes)
- Compiled binaries (`bin/`, spotlight/quicklock executables) — rebuild from source

## Restore sketch

Copy each top-level folder back to its matching location in `$HOME`
(e.g. `kitty/` → `~/.config/kitty/`, `zsh/zshrc` → `~/.zshrc`,
`projects/xfce-panel-popups-cpp/` → `~/.local/share/xfce-panel-popups-cpp/`),
then `./build.sh` inside the C++ project and enable the systemd user services.
