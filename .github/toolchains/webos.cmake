# Builds for LG webOS TVs as Kodi's own webOS app is built: 32-bit Arm with the softfp float ABI, using the
# buildroot-nc4 SDK (https://github.com/openlgtv/buildroot-nc4). WEBOS_SDK in the environment names the SDK's
# folder, after its relocate-sdk.sh has run.
include($ENV{WEBOS_SDK}/share/buildroot/toolchainfile.cmake)
# The SDK looks for packages only in its sysroot, and Kodi's dev kit (KodiConfig.cmake) is outside it: name its
# folder, which cmake/addons passes on as ADDON_DEPENDS_PATH.
if(ADDON_DEPENDS_PATH)
  set(Kodi_DIR ${ADDON_DEPENDS_PATH}/lib/kodi)
endif()

# Kodi's webOS app and the add-ons it ships link libstdc++ in rather than use the TV's, whose version varies by
# model year: so does this add-on (see CMakeLists.txt).
set(SABR_STATIC_CXX_RUNTIME ON)
# Nothing in Kodi's webOS app loads the TV's libz.so.1, so the add-on doesn't count on it either: zlib is linked
# in, built from source since the SDK has only a shared libz (see cmake/ZLIB.cmake).
set(SABR_BUNDLED_ZLIB ON)
