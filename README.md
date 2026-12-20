# Veilleuse

Veilleuse is a small, independent native Wayland PDF viewer for the Noctalia
desktop. Its name is French for a night light. The icon pairs an indigo page and
lavender lines with a warm gold crescent, alongside Lucarne, Lueur and Luciole.

![Veilleuse](docs/screenshot.png)

Veilleuse uses the pinned C++23 Noctalia UI toolkit from Luciole for rendering and
controls, poppler-glib for viewing and libqpdf for page organization.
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
the current page; type a number or a page label (such as `iv`) and press Enter to jump there.

The sidebar (F9) shows page **Thumbnails** or the document **Outline**. Links inside
the document jump to their page, and Alt+← returns to where you were. Web and mail
links open in your default applications; links to other local files are ignored.

## Organize pages

In Thumbnails, click a page to select it; Ctrl+click toggles pages and Shift+click
selects a range. Drag selected thumbnails to change their order; a line shows where they
will land. The buttons below
the sidebar tabs extract, rotate clockwise, delete, insert another PDF after the
selection (or at the end), split at selected pages, and save the rearranged order.
Each action asks for a new output name. A split uses the chosen name as a prefix
and writes `-part-1.pdf`, `-part-2.pdf`, and so on. The opened source is never
overwritten; the result opens in Veilleuse after saving. Rotation here changes
the saved pages, unlike the reading-only Ctrl+←/→ rotation.

The same operations work without Wayland:

```sh
veilleuse pdf extract in.pdf --pages 2-5,9 -o extracted.pdf
veilleuse pdf delete in.pdf --pages 2,4 -o remaining.pdf
veilleuse pdf rotate in.pdf --pages 2-5 --angle 90 -o turned.pdf
veilleuse pdf reorder in.pdf --pages 3,1-2,4 -o reordered.pdf
veilleuse pdf merge a.pdf b.pdf --at 2 -o combined.pdf
veilleuse pdf split in.pdf --pages 2,5
```

Page numbers are one-based. `--at 2` inserts after page 2; split boundaries
end each part and write beside the input using its name. For encrypted CLI
inputs, use `--password-file -` and send the password on standard input, never
as a command-line argument. The window reuses the password entered when the
open PDF was unlocked. An encrypted *inserted* PDF needs to be unlocked first.
Existing output files are refused. qpdf retains the base PDF's bookmarks where
their destination pages survive; imported PDFs' bookmarks are not merged.
Rewriting a digitally signed document invalidates its signature, and Veilleuse
warns when it detects signature fields.

Drag across text to select it and press Ctrl+C to copy. **Find** (Ctrl+F) searches
the whole document in the background, starting at the current page, and highlights
every match. **Night Mode** inverts lightness but keeps hues, so dark text turns
light and figures stay recognizable. **Properties** shows the file, metadata, paper
size and PDF version.

Veilleuse asks for the password of protected documents. It reloads a document
when the file changes on disk and keeps your position.

| Shortcut | Action |
| --- | --- |
| `↑` / `↓`, `J` / `K`, wheel, `Middle-drag` | Scroll (`Shift+wheel` scrolls sideways) |
| `Page Up` / `Page Down`, `Space` / `Shift+Space`, `Backspace` | Scroll by a screen |
| `P` / `N`, `←` / `→` (`H` / `L`) | Previous / next page (`←` / `→` scroll sideways when the page is wider than the window) |
| `Home` / `End` | First / last page |
| `Ctrl+L` or `Ctrl+G` | Go to page (a number or a page label such as `iv`) |
| `Alt+←` / `Alt+→` | Back / forward after following a link |
| `Ctrl++` / `Ctrl+−`, `Ctrl+wheel` | Zoom in / out |
| `Ctrl+0` | Actual size |
| `W` / `F` | Fit width / fit page |
| `D` | Dual pages |
| `Ctrl+←` / `Ctrl+→` | Rotate left / right |
| `Ctrl+I` | Night mode |
| `Ctrl+F`, `F3` or `Enter` / `Shift+F3` or `Shift+Enter` | Find, next / previous match |
| `Ctrl+C` / `Ctrl+A` | Copy selection / select all text |
| `F9` | Sidebar |
| `F10` / `F1` / `Alt+Enter` | Main menu / shortcuts / properties |
| `F11` / `Esc` | Fullscreen / close the current panel or leave fullscreen |
| `Ctrl+O` / `Ctrl+Shift+O` | Open / open with another application |
| `Ctrl+P` | Print |
| `Ctrl+Shift+S` | Save a copy |
| `Ctrl+R` | Reload |
| `Ctrl+W` or `Ctrl+Q` | Close the window |

In the thumbnails, click selects a page, `Ctrl+click` adds or removes one, `Shift+click`
selects a range, and dragging moves the selected pages.

Each document remembers its page, zoom, rotation and layout in
`$XDG_STATE_HOME/veilleuse/history.json` (`~/.local/state/veilleuse/history.json`
by default), together with the sidebar and night mode preferences. The 500 most
recent documents are kept.

Pages render off the UI thread in tiles, so large pages and deep zoom stay smooth.
Annotations and form fields are displayed but cannot be edited. Veilleuse does not
present, but it prints (below); **Open With…** (Ctrl+Shift+O) hands the document to
another application.

## Print

**Print…** (Ctrl+P) opens the desktop print dialog through the XDG Print portal
(`org.freedesktop.portal.Print`). It prints what you see: if you rearranged pages in the
thumbnails without saving, the printout follows that new order, and a password-protected
document is printed after you unlocked it. For these two cases Veilleuse first writes a
temporary copy in `$XDG_CACHE_HOME/veilleuse/` and removes it when the job has been handed on.
An unchanged, unprotected file is sent as it is. Rotation with Ctrl+←/→ is a reading aid and is
not printed.

## Unsaved page order

A page order you changed in the thumbnails exists only in the window until you save it.
Closing the window, reloading (Ctrl+R, or the file changing on disk), opening another
document or opening an unlocked copy asks first: **Save…** writes the order as a new PDF and
then carries on, **Discard** drops it, **Cancel** stays.

## Noctalia colors

To follow your desktop theme, enable **Luciole** under **Noctalia → Settings →
Templates**. Veilleuse reads `$XDG_CONFIG_HOME/luciole/colors.toml`
(`~/.config/luciole/colors.toml` by default) and updates automatically. Without
that file it uses Luciole's built-in dark palette.

Corners follow Noctalia's shell corner-radius setting live, including square corners at zero.

## Arch and CachyOS package

The native `veilleuse` package installs the launcher, icon and the PDF MIME type
for **Open With**. It does not change your default PDF viewer.

## Build the Arch/CachyOS package

From the project root, create the local source archive and run `makepkg`:

```sh
tar -czf packaging/arch/veilleuse-0.5.0.tar.gz --transform='s,^,veilleuse-0.5.0/,' \
  meson.build src assets subprojects/luciole.wrap subprojects/packagefiles tests LICENSE README.md
makepkg -D packaging/arch
```

The recipe takes Veilleuse's source from this local archive and verifies the
downloaded Luciole toolkit against its pinned checksum.

## Copies

- **Save a Copy…** (Ctrl+Shift+S) writes the open PDF, byte for byte, wherever you choose.
- **Save Unlocked Copy…** writes a copy without its password and restrictions (printing,
  copying), using the [qpdf](https://qpdf.sourceforge.io/) library. A PDF that
  needs a password to open must be opened with it first; restrictions alone need nothing. The
  unlocked copy opens right away, and Veilleuse says so when the file had nothing to unlock.

## License

Veilleuse is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License, version 3 or (at your option) any later version. See [LICENSE](LICENSE). Code from other projects keeps its original license; see Credits.

## Credits

Thanks to these open source projects:

- [Luciole](https://github.com/noctalia-dev/luciole) (MIT): the Noctalia UI toolkit Veilleuse is built on, pinned in `subprojects/`.
- [Papers](https://gitlab.gnome.org/GNOME/Papers) (GPL-2.0-or-later): GNOME's document viewer, the model for Veilleuse's layout and features.
- [Poppler](https://poppler.freedesktop.org) (GPL-2.0-or-later): renders the pages and verifies signatures.
- [qpdf](https://github.com/qpdf/qpdf) (Apache-2.0): organizes pages, saves copies and unlocks files.
- [Noctalia](https://github.com/noctalia-dev/noctalia) (MIT): the desktop shell whose palette and look Veilleuse follows.
