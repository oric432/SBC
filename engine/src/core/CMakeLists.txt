add_library(sbc_core STATIC
    settings.cpp
)
target_include_directories(sbc_core PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(sbc_core PUBLIC
    project_options
    third_party::spdlog
    third_party::glaze
)
target_precompile_headers(sbc_core PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/pch.hpp)
