cmake_minimum_required(VERSION 3.20)
project(tickforge_model LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(TICKFORGE_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

add_library(tickforge_warnings INTERFACE)
target_compile_options(tickforge_warnings INTERFACE -Wall -Wextra -Wpedantic -Werror)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  # GCC 16 reports a false-positive -Wstringop-overflow in test_eth.cpp at -O2/-O3.
  target_compile_options(tickforge_warnings INTERFACE -Wno-error=stringop-overflow)
endif()
if(TICKFORGE_SANITIZE)
  target_compile_options(tickforge_warnings INTERFACE
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  target_link_options(tickforge_warnings INTERFACE -fsanitize=address,undefined)
endif()

add_library(tickforge STATIC
  src/engine.cpp
  src/eth_udp_parser.cpp
  src/itch_decoder.cpp
  src/moldudp64_parser.cpp
  src/order_book.cpp
  src/strategy_risk_ouch.cpp
  src/symbol_filter.cpp)
target_include_directories(tickforge PUBLIC include)
target_link_libraries(tickforge PRIVATE tickforge_warnings)

add_executable(tickforge_model
  apps/input.cpp
  apps/json.cpp
  apps/tickforge_model.cpp)
target_link_libraries(tickforge_model PRIVATE tickforge tickforge_warnings)

# zlib is optional: without it, pipe compressed files in with `gzip -dc FILE | tickforge_model -`.
find_package(ZLIB)
if(ZLIB_FOUND)
  target_link_libraries(tickforge_model PRIVATE ZLIB::ZLIB)
  target_compile_definitions(tickforge_model PRIVATE TICKFORGE_HAVE_ZLIB=1)
endif()

enable_testing()

set(TICKFORGE_TEST_SUITES types itch eth mold filter book strategy risk ouch engine)
set(TICKFORGE_TEST_SOURCES tests/test_main.cpp)
foreach(suite IN LISTS TICKFORGE_TEST_SUITES)
  list(APPEND TICKFORGE_TEST_SOURCES tests/test_${suite}.cpp)
endforeach()
add_executable(model_tests ${TICKFORGE_TEST_SOURCES})
target_link_libraries(model_tests PRIVATE tickforge tickforge_warnings)
foreach(suite IN LISTS TICKFORGE_TEST_SUITES)
  add_test(NAME unit_${suite} COMMAND model_tests ${suite})
endforeach()

# End-to-end: scripts/gen_synthetic.py -> tickforge_model, checked against the generator's manifest.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  if(NOT ZLIB_FOUND)
    set(TICKFORGE_E2E_ARGS --no-gzip)
  endif()
  foreach(mode m1 m2 hostile)
    add_test(NAME e2e_${mode}
      COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e_synthetic.py
        --model $<TARGET_FILE:tickforge_model>
        --generator ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/gen_synthetic.py
        --work-dir ${CMAKE_CURRENT_BINARY_DIR}/e2e_${mode}
        --mode ${mode} ${TICKFORGE_E2E_ARGS})
  endforeach()
endif()
