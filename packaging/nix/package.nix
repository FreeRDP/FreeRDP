{
  lib,
  stdenv,

  src,

  cmake,
  pkg-config,
  writableTmpDirAsHomeHook,

  openssl,
  zlib,
  uriparser,
  cjson,
  icu,
  cups,
  cairo,
  libjpeg_turbo,
  libkrb5,

  libopus,
  faad2,
  gsm,
  soxr,
  lame,
  openh264,
  faac,

  sdl3,
  sdl3-ttf,
  sdl3-image,

  libusb1,

  ffmpeg,

  libx11,
  libxcursor,
  libxdamage,
  libxdmcp,
  libxext,
  libxi,
  libxinerama,
  libxrandr,
  libxrender,
  libxtst,
  libxv,
  libxkbcommon,
  libxkbfile,

  withSdl ? true,
  withUsb ? true,
  withServer ? true,
  withFfmpeg ? false,
  withX11 ? false,
  withUnfree ? false,
}:

let
  versionLine = lib.findFirst (lib.hasInfix "set(RAW_VERSION_STRING") (throw "version not found") (
    lib.splitString "\n" (builtins.readFile "${src}/cmake/GetProjectVersion.cmake")
  );
  version = builtins.head (builtins.match ''.*"([^"]+)".*'' versionLine);

  coreDeps = [
    openssl
    zlib
    uriparser
    cjson
    icu
    cups
    cairo
    libjpeg_turbo
    libkrb5
  ];

  codecDeps = [
    libopus
    faad2
    gsm
    soxr
    lame
    openh264
  ]
  ++ lib.optionals withUnfree [ faac ];

  sdlDeps = [
    sdl3
    sdl3-ttf
    sdl3-image
  ];

  usbDeps = [ libusb1 ];

  ffmpegDeps = [ ffmpeg ];

  x11Deps = [
    libx11
    libxcursor
    libxdamage
    libxdmcp
    libxext
    libxi
    libxinerama
    libxrandr
    libxrender
    libxtst
    libxv
    libxkbcommon
    libxkbfile
  ];
in
stdenv.mkDerivation {
  pname = "freerdp";
  inherit version src;

  nativeBuildInputs = [
    cmake
    pkg-config
    writableTmpDirAsHomeHook
  ];

  buildInputs =
    coreDeps
    ++ codecDeps
    ++ lib.optionals withSdl sdlDeps
    ++ lib.optionals withUsb usbDeps
    ++ lib.optionals withFfmpeg ffmpegDeps
    ++ lib.optionals withX11 x11Deps;

  cmakeFlags = [
    "-Wno-dev"
    (lib.cmakeFeature "CMAKE_INSTALL_LIBDIR" "lib")
    (lib.cmakeBool "BUILD_TESTING" false)

    (lib.cmakeBool "WITH_SAMPLE" true)
    (lib.cmakeBool "WITH_PLATFORM_SERVER" false)
    (lib.cmakeBool "USE_UNWIND" false)
    (lib.cmakeBool "WITH_WEBVIEW" false)

    (lib.cmakeBool "WITH_CAIRO" true)
    (lib.cmakeBool "WITH_JPEG" true)
    (lib.cmakeBool "WITH_KRB5" true)

    (lib.cmakeBool "WITH_OPENH264" true)
    (lib.cmakeBool "WITH_FAAD2" true)
    (lib.cmakeBool "WITH_GSM" true)
    (lib.cmakeBool "WITH_LAME" true)
    (lib.cmakeBool "WITH_SOXR" true)

    (lib.cmakeBool "WITH_CLIENT_SDL" withSdl)
    (lib.cmakeBool "WITH_SDL_IMAGE_DIALOGS" withSdl)
    (lib.cmakeBool "CHANNEL_URBDRC" withUsb)
    (lib.cmakeBool "WITH_SERVER" withServer)
    (lib.cmakeBool "WITH_FFMPEG" withFfmpeg)
    (lib.cmakeBool "WITH_SWSCALE" withFfmpeg)
    (lib.cmakeBool "WITH_DSP_FFMPEG" withFfmpeg)
    (lib.cmakeBool "WITH_X11" withX11)
    (lib.cmakeBool "WITH_FAAC" withUnfree)
  ];

  env.NIX_CFLAGS_COMPILE = toString (
    lib.optionals stdenv.hostPlatform.isDarwin [ "-include AudioToolbox/AudioToolbox.h" ]
    ++ lib.optionals stdenv.cc.isClang [ "-Wno-error=incompatible-function-pointer-types" ]
  );

  meta = {
    description = "Remote Desktop Protocol client and server";
    homepage = "https://www.freerdp.com/";
    license = lib.licenses.asl20;
    platforms = lib.platforms.unix;
  };
}
