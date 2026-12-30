add_library(protocols STATIC ws_serialization.cpp)
target_include_directories(protocols PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(protocols PUBLIC project_options sbc_core third_party::glaze)
