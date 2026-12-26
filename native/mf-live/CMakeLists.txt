cmake_minimum_required(VERSION 3.16)
project(mf-live CXX)
add_executable(mf-live mf_live.cpp)
target_link_libraries(mf-live mfplat mf mfuuid ole32 oleaut32 user32 gdi32)
