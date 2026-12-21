cmake_minimum_required(VERSION 3.11)
project(inputstream.sabr CXX)

option(BUILD_ADDON "Build the Kodi add-on (needs Kodi's development files)" ON)
option(BUILD_TESTING "Build the unit tests (needs googletest)" OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The protocol, parsing and buffering code: no Kodi dependency, so the tests build without Kodi.
set(CORE_SOURCES
  src/demux/Demuxer.cpp
  src/demux/TrackBuffer.cpp
  src/js/Engine.cpp
  src/media/CodecProfile.cpp
  src/mp4/Boxes.cpp
  src/mp4/Colour.cpp
  src/mp4/Fragment.cpp
  src/mp4/InitSegment.cpp
  src/net/ReadBody.cpp
  src/player/BandwidthEstimator.cpp
  src/player/Downloader.cpp
  src/player/QualityChooser.cpp
  src/protobuf/Reader.cpp
  src/protobuf/Writer.cpp
  src/sabr/ContextStore.cpp
  src/sabr/Error.cpp
  src/sabr/FormatState.cpp
  src/sabr/Messages.cpp
  src/sabr/NResolver.cpp
  src/sabr/NSolver.cpp
  src/sabr/PlayerCache.cpp
  src/sabr/Properties.cpp
  src/sabr/Reload.cpp
  src/sabr/Request.cpp
  src/sabr/Session.cpp
  src/sabr/StreamFormats.cpp
  src/ump/PartParser.cpp
  src/util/Base64.cpp
  src/util/Gzip.cpp
  src/util/NParam.cpp
  src/util/PercentDecode.cpp
  src/util/Query.cpp
  src/util/RunWithStack.cpp
  src/webm/Cluster.cpp
  src/webm/Colour.cpp
  src/webm/Ebml.cpp
  src/webm/InitSegment.cpp
)

set(CORE_HEADERS
  src/demux/Demuxer.h
  src/demux/Packet.h
  src/demux/TrackBuffer.h
  src/js/Engine.h
  src/media/CodecProfile.h
  src/media/Track.h
  src/mp4/Boxes.h
  src/mp4/Colour.h
  src/mp4/Fragment.h
  src/mp4/InitSegment.h
  src/net/ReadBody.h
  src/net/Transport.h
  src/player/BandwidthEstimator.h
  src/player/Downloader.h
  src/player/QualityChooser.h
  src/protobuf/Reader.h
  src/protobuf/WireType.h
  src/protobuf/Writer.h
  src/sabr/ContextStore.h
  src/sabr/Error.h
  src/sabr/FormatState.h
  src/sabr/Messages.h
  src/sabr/NResolver.h
  src/sabr/NSolver.h
  src/sabr/PlayerCache.h
  src/sabr/Properties.h
  src/sabr/Reload.h
  src/sabr/Request.h
  src/sabr/SegmentSink.h
  src/sabr/Session.h
  src/sabr/StreamFormats.h
  src/ump/PartParser.h
  src/ump/PartType.h
  src/util/Base64.h
  src/util/Gzip.h
  src/util/NParam.h
  src/util/PercentDecode.h
  src/util/Query.h
  src/util/RunWithStack.h
  src/webm/Cluster.h
  src/webm/Colour.h
  src/webm/Ebml.h
  src/webm/Ids.h
  src/webm/InitSegment.h
)

add_library(sabr_core STATIC ${CORE_SOURCES} ${CORE_HEADERS})
target_include_directories(sabr_core PUBLIC src)
set_target_properties(sabr_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
find_package(Threads REQUIRED)
# Windows has no system zlib: depends/windows builds it, and the add-on links it in statically.
if(WIN32)
  set(ZLIB_USE_STATIC_LIBS ON)
endif()
# Set by .github/toolchains/webos.cmake: zlib is built from source and linked in.
if(SABR_BUNDLED_ZLIB)
  include(cmake/ZLIB.cmake)
else()
  find_package(ZLIB REQUIRED)
endif()
include(cmake/QuickJS.cmake)
target_link_libraries(sabr_core PUBLIC Threads::Threads ZLIB::ZLIB quickjs)

if(BUILD_ADDON)
  # Kodi's AddonHelpers (through find_package(Kodi)) builds and packages the add-on. Kodi_DIR is the folder
  # holding KodiConfig.cmake: /usr/lib/kodi/cmake on a Kodi install, or the one Kodi's cmake/addons build
  # passes in.
  find_package(Kodi REQUIRED)

  # KODI_INCLUDE_DIR ends in .../kodi; the sources include <kodi/...>.
  include_directories(${KODI_INCLUDE_DIR}/..)

  set(SABR_SOURCES
    src/kodi/Addon.cpp
    src/kodi/ErrorMessage.cpp
    src/kodi/InputStream.cpp
    src/kodi/KodiTransport.cpp
    src/kodi/StreamInfo.cpp
  )

  set(SABR_HEADERS
    src/kodi/ErrorMessage.h
    src/kodi/InputStream.h
    src/kodi/KodiTransport.h
    src/kodi/StreamInfo.h
  )

  set(DEPLIBS sabr_core)
  # On Android and webOS the add-on links its C++ library in (see .github/toolchains): keep it and the other
  # static libraries to the add-on, their symbols not exported.
  if(ANDROID OR SABR_STATIC_CXX_RUNTIME)
    list(APPEND DEPLIBS -Wl,--exclude-libs,ALL)
  endif()
  # Set by .github/toolchains/webos.cmake: libstdc++ and libgcc are linked in too.
  if(SABR_STATIC_CXX_RUNTIME)
    list(APPEND DEPLIBS -static-libstdc++ -static-libgcc)
  endif()
  build_addon(inputstream.sabr SABR DEPLIBS)
endif()

if(BUILD_TESTING)
  enable_testing()
  add_subdirectory(tests)
endif()
