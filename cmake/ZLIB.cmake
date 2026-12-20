# zlib built in from its release source, for platforms where the add-on can't count on the system's (webOS: see
# .github/toolchains/webos.cmake) and whose SDK has no static library of it. The same release and SHA-256 as
# depends/windows/zlib. Its gz* file functions are left out: the add-on only inflates replies.

set(ZLIB_BUNDLED_URL https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz)
set(ZLIB_BUNDLED_SHA256 9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23)

include(FetchContent)
FetchContent_Declare(zlib URL ${ZLIB_BUNDLED_URL} URL_HASH SHA256=${ZLIB_BUNDLED_SHA256})
FetchContent_GetProperties(zlib)
if(NOT zlib_POPULATED)
  FetchContent_Populate(zlib)
endif()

enable_language(C)
set(ZLIB_BUNDLED_SOURCES)
foreach(name adler32 compress crc32 deflate infback inffast inflate inftrees trees uncompr zutil)
  list(APPEND ZLIB_BUNDLED_SOURCES ${zlib_SOURCE_DIR}/${name}.c)
endforeach()
add_library(zlib_bundled STATIC ${ZLIB_BUNDLED_SOURCES})
target_include_directories(zlib_bundled SYSTEM PUBLIC ${zlib_SOURCE_DIR})
set_target_properties(zlib_bundled PROPERTIES
  C_VISIBILITY_PRESET hidden
  POSITION_INDEPENDENT_CODE ON
)
add_library(ZLIB::ZLIB ALIAS zlib_bundled)
