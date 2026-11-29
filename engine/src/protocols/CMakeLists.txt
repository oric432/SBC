add_library(protocols INTERFACE)
target_include_directories(protocols INTERFACE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(protocols INTERFACE third_party::glaze)
