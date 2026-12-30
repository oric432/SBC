add_library(metrics STATIC
    call_metrics.cpp
    engine_status_source.cpp
    metrics.cpp
    registration_metrics.cpp
    routing_metrics.cpp
)
target_include_directories(metrics PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(metrics PUBLIC
    project_options
    sbc_core
    protocols
)
