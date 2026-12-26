cmake_minimum_required(VERSION 3.16)
project(gst-live C)
add_executable(gst-live gst_live.c)
target_include_directories(gst-live PRIVATE
  "$ENV{GST_DIR}/include/gstreamer-1.0" "$ENV{GST_DIR}/include/glib-2.0"
  "$ENV{GST_DIR}/lib/glib-2.0/include")
target_link_directories(gst-live PRIVATE "$ENV{GST_DIR}/lib")
target_link_libraries(gst-live gstreamer-1.0 gstvideo-1.0 gobject-2.0 glib-2.0 user32 gdi32)
