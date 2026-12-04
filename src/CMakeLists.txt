cmake_minimum_required(VERSION 3.30)
project(dds LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(APPLE)
  add_compile_definitions(DDS_THREADS_GCD DDS_THREADS_STL)
  if(CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")
    add_compile_definitions(DDS_TARGET_APPLE_M1_MAX)
    add_compile_options(-mcpu=apple-m1 -mtune=apple-m1)
  endif()
  set(DDS_THREAD_INCLUDE_DIRS "")
else()
  find_package(Boost REQUIRED)
  set(DDS_THREAD_INCLUDE_DIRS ${Boost_INCLUDE_DIRS})
endif()

include_directories(../include ../examples . ${DDS_THREAD_INCLUDE_DIRS})

set(DDS_LIB_SOURCES
  dds.cpp
  dump.cpp
  ABsearch.cpp
  ABsearch_m1max.cpp
  ABstats.cpp
  CalcTables.cpp
  DealerPar.cpp
  File.cpp
  Init.cpp
  LaterTricks.cpp
  Memory.cpp
  Moves.cpp
  Par.cpp
  PlayAnalyser.cpp
  PBN.cpp
  QuickTricks.cpp
  Scheduler.cpp
  SolveBoard.cpp
  SolverIF.cpp
  System.cpp
  ThreadMgr.cpp
  Timer.cpp
  TimerGroup.cpp
  TimerList.cpp
  TimeStat.cpp
  TimeStatList.cpp
  TransTableS.cpp
  TransTableL.cpp
)

add_library(dds SHARED ${DDS_LIB_SOURCES})
target_include_directories(dds PUBLIC ../include)

set(ALPHA_MU_CLI_SOURCES
  alpha_mu_support.cpp
  alpha_mu_front.cpp
  alpha_mu_worlds.cpp
  alpha_mu_bridge.cpp
  alpha_mu_core.cpp
  alpha_mu_decision.cpp
  alpha_mu_reporting.cpp
  alpha_mu_main.cpp
)

add_executable(alpha_mu ${ALPHA_MU_CLI_SOURCES})
target_link_libraries(alpha_mu PRIVATE dds)

find_package(Doxygen QUIET)

if(DOXYGEN_FOUND)
  add_custom_target(dds_docs
    COMMAND ${DOXYGEN_EXECUTABLE} Doxyfile
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/../docs
    COMMENT "Generating DDS documentation with Doxygen"
    VERBATIM)
endif()

