# Changelog

## [0.4.0](https://github.com/modpapi/scripthook-vi-ps5/compare/v0.3.1...v0.4.0) (2026-12-13)


### Features

* **engine:** build on engine v0.6.0 ([#18](https://github.com/modpapi/scripthook-vi-ps5/issues/18)) ([7f83c64](https://github.com/modpapi/scripthook-vi-ps5/commit/7f83c6494904bb5114c8e78ff5d27bcb7ac63a8d))

## [0.3.1](https://github.com/modpapi/scripthook-vi-ps5/compare/v0.3.0...v0.3.1) (2026-12-12)


### Fixes

* **runtime:** draw the flip overlay in the game's scan-out format (HDR10) ([#16](https://github.com/modpapi/scripthook-vi-ps5/issues/16)) ([64462f1](https://github.com/modpapi/scripthook-vi-ps5/commit/64462f181d39363025fdd343e1583a9e9a517377))

## [0.3.0](https://github.com/modpapi/scripthook-vi-ps5/compare/v0.2.0...v0.3.0) (2026-12-12)


### Features

* **engine:** build on engine v0.5.0 ([#14](https://github.com/modpapi/scripthook-vi-ps5/issues/14)) ([015a038](https://github.com/modpapi/scripthook-vi-ps5/commit/015a0387ce9ac002a697169df20eb07e70c89acf))

## [0.2.0](https://github.com/modpapi/scripthook-vi-ps5/compare/v0.1.1...v0.2.0) (2026-12-11)


### Features

* **engine:** build on engine v0.4.0 ([#13](https://github.com/modpapi/scripthook-vi-ps5/issues/13)) ([b9b450c](https://github.com/modpapi/scripthook-vi-ps5/commit/b9b450ce8508d27c280626c49fb81374d45f3314))
* **release:** game build registry and a release manifest for tools ([#11](https://github.com/modpapi/scripthook-vi-ps5/issues/11)) ([9ce783e](https://github.com/modpapi/scripthook-vi-ps5/commit/9ce783e16a490909295438386ff1882d8ed912d5))

## [0.1.1](https://github.com/modpapi/scripthook-vi-ps5/compare/v0.1.0...v0.1.1) (2026-12-11)


### Fixes

* **engine:** build on engine v0.3.1 and pin only engine release tags ([#7](https://github.com/modpapi/scripthook-vi-ps5/issues/7)) ([68b0eea](https://github.com/modpapi/scripthook-vi-ps5/commit/68b0eead844e4d27114fd7d64ab02f87e2dd3d7f))

## [0.1.0](https://github.com/modpapi/scripthook-vi-ps5/releases/tag/v0.1.0) (2026-12-11)

First release from this repository. The PS5 port moved here from
[modpapi/scripthook-vi](https://github.com/modpapi/scripthook-vi) (v0.2.0 was the last release that
shipped it there); it now builds against the engine in `vendor/scripthook-vi`.

### Features

* **release:** player zip `scripthook-vi-<v>-ps5.zip` (the layout `shvi install --layer ps5` reads),
  the loader payloads, and the PS5 SDK add-on `shvi-sdk-ps5-<v>` for mod authors, unpacked over
  `shvi-sdk-<engine>`
* **sdk:** `sdk/cmake/ShviModPs5.cmake`: `shvi_add_mod()` builds a self-contained PS5 mod image and
  `shvi_add_ps5_loader()` builds `ScriptHookVI.elf` and `shvi_loader.elf`, on top of the engine SDK
* **tests:** every PS5 unit test and the desktop dry run of the runtime run under ctest on Linux and Windows;
  the PS5 pad-mapping test moved here from the engine tests
