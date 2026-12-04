# webkit

[WPE WebKit](https://wpewebkit.org), built for
[pomme](https://github.com/pommelabs/pomme) so that iOS apps running in pomme
get a real `WKWebView`.

This repository holds:

- the pinned WebKit release (`webkit.env`) and our patches to it (`patches/`);
- **libpomme-web**, a small C API over WebKit (`api/pomme_web.h`). pomme
  loads it at run time and calls nothing else, so it never depends on WebKit's
  own API or internals, and WebKit stays a separately loaded LGPL library;
- CI that builds WebKit and libpomme-web for Linux x86_64 and arm64, runs a
  smoke test (load a page, check that it draws, run a script, receive a script
  message) and publishes release archives with checksums, licences and the
  corresponding source.

pomme downloads a release the first time an app creates a web view.

## The C API

See [`api/pomme_web.h`](api/pomme_web.h). In short: `pomme_web_init` starts
WebKit on a thread of its own; `pomme_web_view_new` makes an offscreen view of
a given size and scale; loads, scripts, user scripts, message handlers and
input are queued calls; frames (premultiplied BGRA pixels), navigation and
state changes, script results and script messages arrive through the view's
callback.

Pages draw with Skia on the CPU into shared memory, through WPE's headless
platform, so no GPU or display server is needed. WebKit still loads EGL and
OpenGL ES at start-up, so the machine needs them (on Debian and Ubuntu,
`libegl1`, `libgles2` and `libegl-mesa0`, which desktop installs have). Set `POMME_WEB_GPU=1` to let
WebKit use the GPU where one is available.

## Building

On Ubuntu 24.04 (see `.github/workflows/build.yml` for the packages):

```sh
scripts/build-webkit.sh work "$PWD/work/install"      # hours on a cold cache
cmake -S . -B work/shim -G Ninja -DCMAKE_PREFIX_PATH="$PWD/work/install"
ninja -C work/shim
work/shim/pomme-web-smoke smoke.png
scripts/package.sh work/install work/shim dist
```

`build-webkit.sh` uses ccache, so rebuilding after a change to a patch is
quick.

## Releases

Releases are named `<webkit version>-<revision>`, such as `2.54.4-1`; the
revision counts changes to our patches and C API on one WebKit release. Each
release has, per platform, `pomme-web-<tag>-linux-<arch>.tar.xz` with a
`.sha256`, and `pomme-web-<tag>-source.tar.xz`, the complete corresponding
source. To publish one, bump `POMME_WEB_REVISION` (or the WebKit version) in
`webkit.env` and merge to `main`; CI builds, tests and publishes it. Pushes
to `main` that leave `webkit.env` alone publish nothing.

## Platforms

Linux x86_64 and arm64 now. WPE is WebKit's port for Linux; Windows needs
WebKit's Windows port, which has a different API, and comes later behind the
same `pomme_web.h`.

## Licences

Our code (the C API, scripts and CI) is MIT licensed. WebKit is LGPL and BSD
licensed; see [NOTICE.md](NOTICE.md), which ships in every archive.
