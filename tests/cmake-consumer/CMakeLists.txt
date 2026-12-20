# An external project that uses an installed lftp package. tools/dev/cmake-gate.sh
# builds it against the install prefix with -DCMAKE_PREFIX_PATH=<prefix>.
# C++ is enabled because the static libraries need its runtime.
cmake_minimum_required(VERSION 3.28)
project(consumer C CXX)

find_package(lftp CONFIG REQUIRED)

add_executable(consumer main.c)
target_link_libraries(consumer PRIVATE lftp::api)
