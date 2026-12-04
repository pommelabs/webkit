# Notices

This archive contains [WPE WebKit](https://wpewebkit.org), built from the
release named in `VERSION` with the patches in this repository's `patches/`
folder, and libraries it uses.

- WebKit is free software. Most of it is under the GNU Lesser General Public
  License, version 2 or 2.1 (`share/licenses/webkit/LICENSE-LGPL-2`,
  `LICENSE-LGPL-2.1`), and the rest under BSD-style licences
  (`share/licenses/webkit/LICENSE-APPLE` and the other files there).
- The shared libraries listed in `share/licenses/bundled-libraries.txt` were
  copied from the build machine's distribution packages. Each package's
  copyright and licence file is in `share/licenses/`.
- `libpomme-web` and `include/pomme_web.h` are Pomme Labs' code, under the MIT
  licence (`share/licenses/pomme-web-LICENSE`).

WebKit and the bundled libraries are shared libraries that pomme loads at run
time; you may replace them with your own builds. The complete corresponding
source for this build, with the scripts that produced it, is published next to
this archive on the release page as `pomme-web-<version>-source.tar.xz`, and at
<https://github.com/pommelabs/webkit>. The source of the bundled distribution
packages is in the distribution's archive, at the versions listed in
`bundled-libraries.txt`.
