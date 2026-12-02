# Veilleuse

Veilleuse is a small, independent native Wayland PDF viewer for the Noctalia
desktop. Its name is French for a night light. The icon pairs an indigo page and
lavender lines with a warm gold crescent, alongside Lucarne, Lueur and Luciole.

![Veilleuse](docs/screenshot.png)

Veilleuse uses the pinned C++23 Noctalia UI toolkit from Luciole for rendering and
controls, and poppler-glib (the PDF engine behind GNOME Papers) for documents.
It uses Wayland, EGL/OpenGL ES and GLib/GIO directly, without GTK or Qt.
The Wayland and desktop-entry ID is `local.veilleuse.Viewer`.

## Build and run

On Arch or CachyOS, see the dependencies in [`packaging/arch/PKGBUILD`](packaging/arch/PKGBUILD).
Meson verifies the pinned Luciole source archive on first setup.

```sh
meson setup build
meson compile -C build
meson test -C build --print-errorlogs
./build/veilleuse [FILE]
```

To pick a document from the window, Veilleuse uses the desktop FileChooser portal.
On Umbriel this can be [Luciole's chooser](https://docs.noctalia.dev/luciole/user/file-picker/).

## Reading

Pages scroll continuously. **Dual Pages** shows two pages side by side. The zoom
controls in the lower right switch between **Fit Width**, **Fit Page** and a free
zoom; Ctrl+wheel zooms around the pointer. The page box in the lower left shows
the current page; type a number and press Enter to jump there.

The sidebar (F9) shows page **Thumbnails** or the document **Outline**. Links inside
the document jump to their page, and Alt+← returns to where you were. Web and mail
links open in your default applications; links to other local files are ignored.

Drag across text to select it and press Ctrl+C to copy. **Find** (Ctrl+F) searches
the whole document in the background, starting at the current page, and highlights
every match. **Night Mode** inverts lightness but keeps hues, so dark text turns
light and figures stay recognizable. **Properties** shows the file, metadata, paper
size and PDF version.

Veilleuse asks for the password of protected documents. It reloads a document
when the file changes on disk and keeps your position.

| Shortcut | Action |
| --- | --- |
| `Page Down` / `Page Up`, `Space` / `Shift+Space` | Scroll by a screen |
| `N` / `P`, `←` / `→` | Next / previous page |
| `Home` / `End` | First / last page |
| `Ctrl+L` | Go to page |
| `Alt+←` / `Alt+→` | Back / forward after following a link |
| `Ctrl++` / `Ctrl+−`, `Ctrl+wheel` | Zoom in / out |
| `Ctrl+0` | Actual size |
| `W` / `F` | Fit width / fit page |
| `D` | Dual pages |
| `Ctrl+←` / `Ctrl+→` | Rotate left / right |
| `Ctrl+I` | Night mode |
| `Ctrl+F`, `F3` / `Shift+F3` | Find, next / previous match |
| `Ctrl+C` / `Ctrl+A` | Copy selection / select all text |
| `Middle-drag` | Pan |
| `F9` / `F1` / `Alt+Enter` | Sidebar / shortcuts / properties |
| `F11` / `Esc` | Fullscreen / close the current panel or leave fullscreen |
| `Ctrl+O` / `Ctrl+Shift+O` | Open / open with another application |
| `Ctrl+R` | Reload |
| `Ctrl+W` or `Ctrl+Q` | Close the window |

Each document remembers its page, zoom, rotation and layout in
`$XDG_STATE_HOME/veilleuse/history.json` (`~/.local/state/veilleuse/history.json`
by default), together with the sidebar and night mode preferences. The 500 most
recent documents are kept.

Pages render off the UI thread in tiles, so large pages and deep zoom stay smooth.
Annotations and form fields are displayed but cannot be edited, and printing and
presentation mode are not part of this first version.

## Noctalia colors

To follow your desktop theme, enable **Luciole** under **Noctalia → Settings →
Templates**. Veilleuse reads `$XDG_CONFIG_HOME/luciole/colors.toml`
(`~/.config/luciole/colors.toml` by default) and updates automatically. Without
that file it uses Luciole's built-in dark palette.

## Arch and CachyOS package

The native `veilleuse` package installs the launcher, icon and the PDF MIME type
for **Open With**. It does not change your default PDF viewer.

## Build the Arch/CachyOS package

From the project root, create the local source archive and run `makepkg`:

```sh
tar -czf packaging/arch/veilleuse-0.1.0.tar.gz --transform='s,^,veilleuse-0.1.0/,' \
  meson.build src assets subprojects/luciole.wrap subprojects/packagefiles tests LICENSE README.md
makepkg -D packaging/arch
```

The recipe takes Veilleuse's source from this local archive and verifies the
downloaded Luciole toolkit against its pinned checksum.

## Copies

- **Save a Copy…** (Ctrl+Shift+S) writes the open PDF, byte for byte, wherever you choose.
- **Save Unlocked Copy…** writes a copy without its password and restrictions (printing,
  copying), using [qpdf](https://qpdf.sourceforge.io/) (`sudo pacman -S qpdf`). A PDF that
  needs a password to open must be opened with it first; restrictions alone need nothing. The
  unlocked copy opens right away.
