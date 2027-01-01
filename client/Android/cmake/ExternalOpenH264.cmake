include(ExternalProject)
include(DepVersions)

# Map Android ABI to OpenH264 architecture names
if(ANDROID_ABI STREQUAL "arm64-v8a")
  set(H264_ARCH "arm64")
elseif(ANDROID_ABI STREQUAL "armeabi-v7a")
  set(H264_ARCH "arm")
elseif(ANDROID_ABI STREQUAL "x86_64")
  set(H264_ARCH "x86_64")
elseif(ANDROID_ABI STREQUAL "x86")
  set(H264_ARCH "x86")
elseif(ANDROID_ABI STREQUAL "riscv64")
  set(H264_ARCH "riscv64")
else()
  message(FATAL_ERROR "ExternalOpenH264: unsupported ABI '${ANDROID_ABI}'")
endif()

ExternalProject_Add(
  openh264
  DOWNLOAD_EXTRACT_TIMESTAMP OFF
  SOURCE_DIR ${CMAKE_SOURCE_DIR}/external/openh264
  URL https://github.com/cisco/openh264/archive/refs/tags/${OPENH264_TAG}.tar.gz
  URL_HASH ${OPENH264_HASH}
  LIST_SEPARATOR |
  PATCH_COMMAND
    sh -c "patch -p1 -i \"$1\" && patch -p1 -i \"$2\"" _
    ${CMAKE_CURRENT_LIST_DIR}/0001-riscv64-support.patch
    ${CMAKE_CURRENT_LIST_DIR}/0002-openh264-pkgconfig-patch.patch
  CONFIGURE_COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different <SOURCE_DIR> <BINARY_DIR>
  BUILD_COMMAND
    ${CMAKE_COMMAND} -E env "PATH=${NDK_ROOT}:$ENV{PATH}" make ENABLEPIC=Yes LDFLAGS=-static-libstdc++ OS=android
    NDKROOT=${NDK_ROOT} NDK_TOOLCHAIN_VERSION=clang TARGET=android-${NDK_API_LEVEL} NDKLEVEL=${NDK_API_LEVEL}
    ARCH=${H264_ARCH} -j libraries
  INSTALL_COMMAND
    ${CMAKE_COMMAND} -E env "PATH=${NDK_ROOT}:$ENV{PATH}" make OS=android NDKROOT=${NDK_ROOT}
    NDK_TOOLCHAIN_VERSION=clang TARGET=android-${NDK_API_LEVEL} NDKLEVEL=${NDK_API_LEVEL} ARCH=${H264_ARCH}
    PREFIX=${DEPS_INSTALL_DIR} LIBDIR_NAME=${CMAKE_INSTALL_LIBDIR}
    SHAREDLIB_DIR=${DEPS_INSTALL_DIR}/${CMAKE_INSTALL_LIBDIR} -j install
)
