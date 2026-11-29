cmake_minimum_required(VERSION 3.22.1)
project(metronome LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(metronome SHARED ClickEngine.cpp jni.cpp)
# Weak links to newer AAudio calls, guarded by __builtin_available, so the app
# still loads on Android 8.1 (where those calls don't exist yet).
target_compile_options(metronome PRIVATE -Wall -Wextra -O2 -D__ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__ -Werror=unguarded-availability)
# Drop unused code from the static C++ runtime.
target_link_options(metronome PRIVATE -Wl,--gc-sections)
target_link_libraries(metronome aaudio log)
