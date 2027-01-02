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

if(BUILD_TESTS)
    add_executable(metrics_tests tests/test_metrics.cpp)
    target_link_libraries(metrics_tests PRIVATE metrics third_party::catch2)
    add_test(NAME metrics_tests COMMAND metrics_tests)
endif()
