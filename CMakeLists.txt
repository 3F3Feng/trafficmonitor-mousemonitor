cmake_minimum_required(VERSION 3.16)
project(MouseMonitor CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(MouseMonitor SHARED src/MouseMonitor.cpp)
target_include_directories(MouseMonitor PRIVATE include)
target_link_libraries(MouseMonitor PRIVATE winhttp setupapi hid gdi32 user32 gdiplus dwrite ole32)

if(MSVC)
  target_compile_options(MouseMonitor PRIVATE /utf-8 /W3 /EHsc)
  target_compile_definitions(MouseMonitor PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
else()
  target_compile_options(MouseMonitor PRIVATE -Wall -O2)
  target_compile_definitions(MouseMonitor PRIVATE UNICODE _UNICODE)
endif()

set_target_properties(MouseMonitor PROPERTIES PREFIX "" OUTPUT_NAME "MouseMonitor")
