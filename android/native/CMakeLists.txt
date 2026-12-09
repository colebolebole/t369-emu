# Native library for the Android app: Unicorn (ARM target only) + the T369 emulator core + JNI glue.
# Built by build_native.bat with the NDK's CMake toolchain, once per ABI; the .so files go to
# app/src/main/jniLibs/<abi>/ so Gradle only packages them.
cmake_minimum_required(VERSION 3.18)
project(t369native C)

set(UNICORN_SRC "${CMAKE_CURRENT_LIST_DIR}/../../third_party/unicorn-src-dl/unicorn-2.1.4" CACHE PATH "Unicorn source")
set(UNICORN_ARCH "arm" CACHE STRING "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(UNICORN_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(UNICORN_INSTALL OFF CACHE BOOL "" FORCE)
set(UNICORN_LEGACY_STATIC_ARCHIVE OFF CACHE BOOL "" FORCE)
add_subdirectory(${UNICORN_SRC} unicorn EXCLUDE_FROM_ALL)

set(CORE "${CMAKE_CURRENT_LIST_DIR}/../../c")
add_library(t369 SHARED ${CORE}/t369.c ${CORE}/sim.c jni.c)
target_include_directories(t369 PRIVATE ${CORE} ${UNICORN_SRC}/include)
target_compile_options(t369 PRIVATE -O2 -Wno-unused-parameter)
target_link_libraries(t369 PRIVATE unicorn log android)
target_link_options(t369 PRIVATE "-Wl,-z,max-page-size=16384")
