cmake_minimum_required(VERSION 3.20)
project(ijkplayer_win C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT WIN32)
  message(WARNING "ijkplayer-win targets Windows; building elsewhere is only useful for syntax checks")
endif()

# FFmpeg shared dev package (BtbN win64 gpl-shared or gyan full-shared).
# Point FFMPEG_DIR at the extracted root (contains include/ and lib/).
if(NOT DEFINED ENV{FFMPEG_DIR} AND NOT FFMPEG_DIR)
  message(FATAL_ERROR "Set FFMPEG_DIR to the FFmpeg shared dev package root (include/ + lib/)")
endif()
if(NOT FFMPEG_DIR)
  set(FFMPEG_DIR "$ENV{FFMPEG_DIR}")
endif()

# SDL2 VC development package. Point SDL2_DIR at the extracted root
# (contains include/ and lib/x64/).
if(NOT DEFINED ENV{SDL2_DIR} AND NOT SDL2_DIR)
  message(FATAL_ERROR "Set SDL2_DIR to the SDL2 VC development package root (include/ + lib/x64/)")
endif()
if(NOT SDL2_DIR)
  set(SDL2_DIR "$ENV{SDL2_DIR}")
endif()

add_executable(ijkplayer-win ijkplayer_win.c)

target_include_directories(ijkplayer-win PRIVATE
  "${FFMPEG_DIR}/include"
  "${SDL2_DIR}/include"
)

target_link_directories(ijkplayer-win PRIVATE
  "${FFMPEG_DIR}/lib"
  "${SDL2_DIR}/lib/x64"
)

target_link_libraries(ijkplayer-win PRIVATE
  avformat
  avcodec
  avutil
  swscale
  swresample
  SDL2
)

if(WIN32)
  # FFmpeg network/TLS and SDL dependencies on Windows
  target_link_libraries(ijkplayer-win PRIVATE
    ws2_32
    secur32
    bcrypt
    crypt32
    mfplat
    mfuuid
    strmiids
    user32
    gdi32
    winmm
    imm32
    ole32
    oleaut32
    version
    setupapi
  )
  target_compile_definitions(ijkplayer-win PRIVATE
    _CRT_SECURE_NO_WARNINGS
    WIN32_LEAN_AND_MEAN
    NOMINMAX
  )
  if(MSVC)
    target_compile_options(ijkplayer-win PRIVATE /W3 /utf-8)
  endif()
endif()
