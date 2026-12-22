Software emulator of the PS5 AMPR file APIs: a fakelib `libSceAmpr.sprx`
for games run from dumps, whether a .pkg mounted by
[kraken-mount](https://github.com/quer3q/kraken-mount), zstd or LZ4 packs,
or plain files. 

It is a Rust rewrite of [drakmor/ampr_emu](https://github.com/drakmor/ampr_emu).

## Compatibility

By harsh estimate, about 90% of games run well. Games that stream a lot of
data while you play can stutter. Games reported as working are on the
[compatibility list](https://github.com/quer3q/ampr-emu-ng/issues?q=label%3Aworks);
a title there may still name the original problem, and the last comment
gives the version that works.

> [!WARNING]
> Games that stream a lot of data while you play can stutter.

## Reporting a game

Open an issue with the
[Game report form](https://github.com/quer3q/ampr-emu-ng/issues/new?template=game-report.yml);
blank issues are turned off. Use one issue per game, and search open and
closed issues for the title ID first: if the game is already there, add a
comment instead.

For a crash, a hang or stutter, attach the debug build's logs as files.
Take `libSceAmpr-debug.sprx` from the
[latest release](https://github.com/quer3q/ampr-emu-ng/releases), rename
it to `libSceAmpr.sprx` and put it in the game's `fakelib/` in place of the
release file. The form lists which logs to collect.

### Make packs

[ps5-dump-forge](https://github.com/quer3q/ps5-dump-forge) builds PKGs, zstd
packs and LZ4 packs. Other tools that write the same formats should work too,
but are untested.

### Build

The build needs Docker. The first run builds the toolchain image
`ampr-emu-ng-ps5:latest` from `ps5/Dockerfile` (Rust 1.100.0, LLVM 19,
ps5-payload-sdk v0.45); `AMPR_PS5_IMAGE` picks another image.

```sh
./ps5/build-docker.sh            # make dist
```

`dist` builds the PRX, checks it with `tools/verify_payload_prx.py` and
copies two files to the project root:

- `libSceAmpr.sprx`, the release build;
- `libSceAmpr-debug.sprx`, the same runtime plus metrics, tuning and
  failure logs, for testing ([docs/debug-build.md](docs/debug-build.md)).

Every push to main also publishes both files as the
[beta pre-release](https://github.com/quer3q/ampr-emu-ng/releases/tag/beta);
its launch notice reads `v<version>-beta.<commit>`.

## Thanks

- [drakmor/ampr_emu](https://github.com/drakmor/ampr_emu), the C++ AMPR
  emulator this project ports.
- [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk), the PS5
  toolchain and libraries.
- [AnyPS5](https://github.com/boykopovar/AnyPS5), for its libSceAmpr
  implementation and notes on the libc exports of retail libSceAmpr.

## License

GPL-3.0-or-later, the same as upstream (`LICENSE`).
