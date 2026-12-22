cmake_minimum_required(VERSION 3.20.0)

# The module from this repo, by path. In your own project it is an entry in
# west.yml instead (the README's step 1).
list(APPEND ZEPHYR_EXTRA_MODULES ${CMAKE_CURRENT_LIST_DIR}/../..)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(quickstart)
target_sources(app PRIVATE src/main.c src/wifi.c)
