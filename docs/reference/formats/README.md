# Runtime Asset Formats

uniOS uses generated binary asset formats in the runtime filesystem.

- [UOIC](uoic.md): icon packages.
- [UOCU](uocu.md): cursor packages.
- [UOF](uof.md): font files.
- [UOWP](uowp.md): wallpaper packages.

The source assets live under `appicons/`, `glyphs/`, `assets/`, and `cursors/`. Icons, glyphs, cursors, and fonts are regenerated with `tools/appicon_rasterize.py`, `tools/cursor_rasterize.py`, and `tools/uof_convert.py` and committed under `rootfs/usr/share/` as prebuilt snapshots. App icons are also regenerated at build time from `appicons/*.svg` and staged over those snapshots so SVG changes always reach the runtime image. The default wallpaper package (`.uowp`) is generated at build time from `assets/wallpapers/`.
