cmake_minimum_required(VERSION 3.20)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(daqiri_filler_pacing LANGUAGES CXX)
  find_package(daqiri CONFIG REQUIRED)
endif()

add_executable(daqiri_example_filler_pacing filler_pacing.cpp)
target_compile_features(daqiri_example_filler_pacing PRIVATE cxx_std_17)
if(COMMAND link_daqiri_bench)
  link_daqiri_bench(daqiri_example_filler_pacing)
  set_target_properties(daqiri_example_filler_pacing PROPERTIES
    INSTALL_RPATH "$ORIGIN/../${CMAKE_INSTALL_LIBDIR}")
  install(TARGETS daqiri_example_filler_pacing RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
  install(FILES CMakeLists.txt filler_pacing.cpp README.md tx.yaml rx.yaml plot_gaps.py
          DESTINATION ${CMAKE_INSTALL_DATADIR}/daqiri/examples/filler_pacing)
else()
  target_link_libraries(daqiri_example_filler_pacing PRIVATE daqiri::daqiri)
endif()
