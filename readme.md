# zmk-config

My [ZMK](https://zmk.dev/) firmware config. One shared 34-key keymap
([`config/custom.keymap`](config/custom.keymap)) runs on every board I use:

| Board                 | Adapter                                          |
| --------------------- | ------------------------------------------------ |
| MoErgo Go60 + Cirque  | [`config/go60.keymap`](config/go60.keymap)       |
| Glove80               | [`config/glove80.keymap`](config/glove80.keymap) |
| Cradio (Ferris Sweep) | [`config/cradio.keymap`](config/cradio.keymap)   |

Each `<board>.keymap` maps the 34 shared keys onto the board's physical layout
and fills the extra keys with board-specific bindings.

## Go60 layout

![go60 keymap](draw/go60.svg)

Generated with [keymap-drawer](https://github.com/caksoylar/keymap-drawer) via
`just draw-go60`. The legend in the middle of a key is the tap, the bottom
legend is the hold, and the top legend is the shifted value.

## Keymap

- **Graphite** alphas on the base layer. The Nav layer has double-tap keys that
  switch the base layer to an alternative with adaptive keys (Alt), QWERTY or a
  plain tap-only layer.
- **Miryoku-style layers.** Each thumb key opens a layer when held: Nav, Mouse,
  Media on the left; Sym, Num, Fun on the right. Holding Q opens a Button layer
  with clipboard keys and mouse clicks.
- **Timerless homerow mods.** The hold-taps use the `balanced` flavor with a 280
  ms tapping term and resolve as a tap if pressed within 150 ms of the previous
  key. Holds only trigger when the next key is on the other hand, checked on
  release so mods on the same hand can still be combined.
- **Symbols on combos and holds.** Holding `,` `.` `/` `'` gives `?` `>` `<`
  `_`. Bottom-row combos give `Enter`, `Esc`, `( )`, `{ }`, `;`, `=>` and `<=`.
- **Adaptive keys** (Alt base layer). Tab after a letter types its common
  same-finger partner (`e→u`, `r→l`, `s→ch`, …), and Space after `.` adds a
  sticky shift for the next sentence.
- **Smart shift thumb.** Tap for sticky shift, tap again for Delete, hold for
  the Fun layer. Caps Word sits on the Nav layer (Caps Lock when shifted) and
  turns `'` into `_` while it is active.

On the Go60, the right trackpad moves the pointer and the left one scrolls. Both
slow down whenever a non-base layer is active
([`config/go60-cirque.dtsi`](config/go60-cirque.dtsi)).

## Building

The toolchain comes from Nix (`flake.nix`, loaded by direnv). `config/west.yml`
pins ZMK (MoErgo's fork, for Go60 support), Zephyr and all modules.

```bash
direnv allow      # enter the build environment
just init         # fetch ZMK, Zephyr and modules
just build go60   # → firmware/go60_lh.uf2, firmware/go60_rh.uf2
just list         # all targets in build.yaml
just draw-go60    # re-render draw/go60.svg
```

CI builds every target in `build.yaml` on push. Run `just` to list all recipes.

## Credits

Based on [urob/zmk-config](https://github.com/urob/zmk-config) (workspace,
tooling, homerow mod approach) and
[Miryoku](https://github.com/manna-harbour/miryoku_zmk) (layer structure).
