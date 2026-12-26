cmake_minimum_required(VERSION 3.16)
project(mpv-live C)
add_executable(mpv-live mpv_live.c)
target_link_libraries(mpv-live user32 gdi32)
