# τūī

```
   ___
  (o  )>
  ( @@)
  /   \
  ^^ ^^
```

## Options

```
tui [--mono] [--mouse]
```

- `--mono`: no colour. Selection shows in reverse video and hot letters are
  underlined. This is also on when `NO_COLOR` is set.
- `--mouse`: use the mouse, which is off by default.
  - Click a menu title then an item, or press, drag and let go.
  - The first click in a window only activates it.
  - Drag a title to move a window, double-click a title to zoom, click
    `[■]` to close, and drag the bottom-right corner to resize.
  - In a terminal window, drag to select (double-click for a word,
    triple-click for a line). Letting go copies to the clipboard (OSC 52,
    plus `pbcopy` on macOS), and middle-click pastes.
  - Programs that ask for the mouse (vim, htop) get it instead.
  - The wheel scrolls full-screen programs such as `less`.

The look and feel follow the Apple II Human Interface Guidelines; see
[docs/style-guide.md](docs/style-guide.md).

![screenshot 1](docs/shot1.png)

![screenshot 2](docs/shot2.png)

![screenshot freebsd](docs/shot3.png)
