add_library(metrics STATIC
    engine_status_source.cpp
)
target_include_directories(metrics PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(metrics PUBLIC
    project_options
    sip
    protocols
)
