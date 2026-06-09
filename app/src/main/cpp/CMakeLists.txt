cmake_minimum_required(VERSION 3.18.1)
project("liveobsengine")

add_library(liveobsengine SHARED native-lib.cpp)

find_library(log-lib log)

target_compile_options(liveobsengine PRIVATE -Wall -Wextra)

target_link_libraries(liveobsengine ${log-lib} android mediandk)
