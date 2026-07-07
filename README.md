# wtype
xdotool type for wayland

> **Fork note.** This is a fork of [atx/wtype](https://github.com/atx/wtype) with a fix for
> **text input into browsers and browser-based (Electron) apps** — VS Code, Slack, Discord, etc.
> Upstream `wtype` drops or scrambles characters there because Chromium/Electron resolve keys by
> physical *position*, not by the uploaded keymap; native Wayland apps are unaffected. The fix
> restricts synthetic keycodes to a safe printable-row allowlist (with dynamic remapping for long
> inputs). For Electron targets, also pass a **non-zero inter-key delay** — `-d 1` is enough.
>
> Fix lives on branch [`fix/keycode-allowlist`](https://github.com/xilec/wtype/tree/fix/keycode-allowlist).

## Install (this fork)

### Nix (flakes)

```bash
# Run it directly (note the -d 1 for Electron/Chromium targets)
nix run github:xilec/wtype/fix/keycode-allowlist -- -d 1 "hello ∇⋅∇ψ"

# Or add it as a flake input and use packages.<system>.default:
#   inputs.wtype.url = "github:xilec/wtype/fix/keycode-allowlist";
```

### Debian / Ubuntu (apt)

```bash
# Build dependencies (wayland-scanner ships in libwayland-bin)
sudo apt install build-essential meson ninja-build pkg-config \
                 libwayland-dev libwayland-bin libxkbcommon-dev

git clone -b fix/keycode-allowlist https://github.com/xilec/wtype
cd wtype
meson setup build && ninja -C build && sudo ninja -C build install

wtype -d 1 "hello"
```

[![Packaging status](https://repology.org/badge/vertical-allrepos/wtype.svg)](https://repology.org/project/wtype/versions)

## Building

```
meson build
ninja -C build
sudo ninja -C build install
```

## Usage

```
# Type unicode characters
wtype ∇⋅∇ψ = ρ
```

To press/release modifiers, `-M`/`-m` can be used respectively.

```
# Press Ctrl+C
wtype -M ctrl c -m ctrl
```

To alter delay between keystrokes, `-d`.

```
# delay of 0 when typing "foo", 120ms on "bar"
wtype foo -d 120 bar

# also applied on stdin
echo everything | wtype -d 12 -
```

To press/release a named key (as given by [xkb_keysym_get_name](https://xkbcommon.org/doc/current/group__keysyms.html)),
`-P`/`-p` can be used.

```
# Press and release the Left key
wtype -P left -p left
```

Note that when wtype terminates, all the pressed keys/modifiers get released, as the compositor destroys the associated
virtual keyboard object. To help performing a more complicated sequence of key presses, `-s` can be used to insert delays into the stream of key events.

```
# Hold the Right key for 1000ms
wtype -P right -s 1000 -p right
```
