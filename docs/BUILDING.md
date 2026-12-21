# Building inputstream.sabr

inputstream.sabr is a Kodi binary add-on: a shared library plus `addon.xml`, built with CMake against Kodi's
add-on development kit. It targets Kodi 21 (Omega), InputStream API 3.3.0.

## On a Vero (or any Linux box running Kodi)

A Kodi install that ships its development files has everything the build needs:

- `/usr/include/kodi` (the add-on headers) and `/usr/lib/kodi/cmake/KodiConfig.cmake` (Kodi's CMake helpers),
- a C++17 compiler, a C11 compiler, CMake 3.11 or later, and Ninja or Make,
- googletest (`libgtest-dev`) for the unit tests, and zlib (`zlib1g-dev`).

Configuring downloads QuickJS-ng's release amalgamation (`cmake/QuickJS.cmake`: the version, address and
SHA-256), the JavaScript engine that solves `n`, and builds it in on every platform. For an offline build,
unpack `quickjs-amalgam.zip` somewhere and pass `-DQUICKJS_SOURCE_DIR=<that folder>`. The `n` solver's
scripts (yt-dlp-ejs) are in `inputstream.sabr/resources/ejs`; `python tools/update-ejs.py <version>` replaces
them from PyPI.

On OSMC's Vero V these are all installed. `tools/vero-build.sh` drives the whole build from your PC over ssh:

```sh
VERO=osmc@<device address> sh tools/vero-build.sh          # build, test, package
VERO=osmc@<device address> sh tools/vero-build.sh install  # also install into ~/.kodi/addons
```

It copies the working tree (including changes not yet committed) to `~/inputstream.sabr/src` on the device,
builds in `~/inputstream.sabr/build`, runs the unit tests, and leaves the packaged add-on in
`~/inputstream.sabr/install/inputstream.sabr`. Set `VERO_KEY` when your key isn't `~/.ssh/id_rsa`.

Kodi loads an add-on's library once, so restart Kodi after installing a new build. The first install also needs
the add-on enabled (Settings > Add-ons > My add-ons > VideoPlayer InputStream).

To build by hand on the device itself:

```sh
cmake -S . -B build -G Ninja -DKodi_DIR=/usr/lib/kodi/cmake -DPACKAGE_ZIP=ON -DBUILD_TESTING=ON \
  -DCMAKE_INSTALL_PREFIX="$PWD/install"
ninja -C build
(cd build && ctest --output-on-failure)
ninja -C build install
```

`PACKAGE_ZIP=ON` makes `install` lay the add-on out as Kodi expects it in `addons/` (library and `addon.xml`
in one folder) instead of spreading it over `/usr/lib/kodi` and `/usr/share/kodi`.

### Trying a build

`tools/play.py` plays a video through the installed add-on without any change to the YouTube add-on. It runs
inside Kodi, borrows the installed plugin.video.youtube's InnerTube code to fetch a signed-out app client's
player response, offers every video format of the codec asked for (starting with the smallest, so the
add-on's quality choice takes over), every audio track, and up to ten caption tracks as WebVTT subtitle files,
and plays the SABR address with the properties inputstream.sabr reads:

```sh
kodi-send --action="RunScript(/home/osmc/inputstream.sabr/src/tools/play.py,<video id>)"
kodi-send --action="RunScript(/home/osmc/inputstream.sabr/src/tools/play.py,<video id>,android,vp9hdr,2160)"
```

The optional arguments are the YouTube add-on's player client (`android`, `ios`, `visionos`, or `tv` signed
in), the video codec (`avc1`, `av1` or `vp9`, or `av1hdr` or `vp9hdr` for HDR), the tallest picture to
offer, and a bandwidth cap in kbit/s; with a cap, playback starts at the tallest format, so the cap makes the
add-on switch down. What it chose goes to `/tmp/sabr-play.json`; Kodi's JSON-RPC `Player.GetProperties` shows the time
moving, the video height as the quality changes, and the audio streams and subtitles offered. Each quality
switch is logged (`switching video to itag ...`) when Kodi's debug log is on.

Kodi reads an add-on's `addon.xml` when it starts or rescans add-ons, and only passes the ListItem properties
it declares: after installing a build that declares new ones, run `kodi-send --action="UpdateLocalAddons"`
(or restart Kodi).

## Inside Kodi's own add-on build

Like Kodi's other binary add-ons, it also builds through Kodi's `cmake/addons` project, which is how CI builds
it. From a checkout of [xbmc/xbmc](https://github.com/xbmc/xbmc) at `21.3-Omega`:

```sh
mkdir -p addon-defs/inputstream.sabr
echo "inputstream.sabr https://github.com/anxdpanic/inputstream.SABR main" > addon-defs/inputstream.sabr/inputstream.sabr.txt
echo all > addon-defs/inputstream.sabr/platforms.txt
cmake -S xbmc/cmake/addons -B build -DADDONS_TO_BUILD=inputstream.sabr \
  -DADDONS_DEFINITION_DIR="$PWD/addon-defs" -DADDON_SRC_PREFIX="$PWD/.." -DPACKAGE_ZIP=ON \
  -DCMAKE_INSTALL_PREFIX="$PWD/install"
cmake --build build
```

`ADDON_SRC_PREFIX` points at the folder holding this checkout, so the local sources are built instead of the
ones the definition file names. The checkout's folder must be named `inputstream.sabr`, the add-on's id.

Other platforms take more arguments to that first `cmake`, as CI passes them:

| Platform | Arguments |
|---|---|
| Linux armhf, from x86_64 | `-DCMAKE_TOOLCHAIN_FILE=<checkout>/.github/toolchains/linux-armhf.cmake`, with `g++-arm-linux-gnueabihf` and `zlib1g-dev:armhf` installed (CI uses Debian 11, as below) |
| Android | `-DCMAKE_TOOLCHAIN_FILE=<checkout>/.github/toolchains/android.cmake`, with `ANDROID_NDK_HOME`, `ANDROID_ABI` (`arm64-v8a` or `armeabi-v7a`) and `ANDROID_PLATFORM` (`android-21`) in the environment |
| webOS (LG TVs), from x86_64 | `-DCMAKE_TOOLCHAIN_FILE=<checkout>/.github/toolchains/webos.cmake`, with `WEBOS_SDK` in the environment naming the [buildroot-nc4](https://github.com/openlgtv/buildroot-nc4) SDK's folder (`arm-webos-linux-gnueabi_sdk-buildroot`, after its `relocate-sdk.sh` has run); zlib, libstdc++ and libgcc are linked in |
| Windows | `-G "Visual Studio 17 2022" -A x64`; zlib is built from `depends/windows` and linked in statically |
| macOS | none; `CMAKE_OSX_ARCHITECTURES="arm64;x86_64"` in the environment makes one build for both |

## Unit tests without Kodi

Everything under `src/` except `src/kodi/` is plain C++17 (the `sabr_core` library), so its tests build on any
machine with googletest and no Kodi:

```sh
cmake -S . -B build -DBUILD_ADDON=OFF -DBUILD_TESTING=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

## Continuous integration

`.github/workflows/build.yml` runs on every push to `main`, every `v*` tag and every pull request:

| Job | Does |
|---|---|
| Formatting | `clang-format --dry-run --Werror` (version 18.1.8, Kodi's `.clang-format`) over every `.cpp` and `.h` |
| Unit tests | builds the Kodi-free core with `BUILD_ADDON=OFF` and runs its googletest suite, on x86_64 and aarch64 |
| Add-on | builds through Kodi's `cmake/addons` at `21.3-Omega`, as above, for Linux (x86_64, aarch64, armhf; in Debian 11, so the add-on loads on glibc 2.31 and newer), Android (arm64-v8a, armeabi-v7a), webOS (armv7, with the buildroot-nc4 SDK), Windows (x86_64) and macOS (universal), uploading each add-on zip; for a `v*` tag (or a manual run with *all_platforms*) also Android (x86_64, x86) and Windows (x86). `.github/platforms.json` lists them |
| Release | for a `v*` tag, once everything passes: a GitHub release named after the tag, with every zip attached; a tag with a suffix (`v21.1.0-beta1`) makes a pre-release |

To release, set the version in `inputstream.sabr/addon.xml.in`, commit, then tag and push the tag:
`git tag v<version>` and `git push origin v<version>`.

To format before committing: `pip install clang-format==18.1.8`, then `clang-format -i` on the changed files.
