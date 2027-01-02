add_library(net STATIC
    dns_resolver.cpp
    pj_status_error.cpp
    rtp/rtp_cpp.cpp
    rtp/media_bridge.cpp
    rtp/rtp_inactivity_timer.cpp
    rtp/pjmedia_endpoint.cpp
    rtp/codec_session.cpp
    rtp/audio_transcoder.cpp
    rtp/transcoded_rtp_stream.cpp
    rtp/transcode_session.cpp
)
target_compile_definitions(net PRIVATE RTPCPP_USE_BOOST_ASIO)

target_include_directories(net PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(net PUBLIC
    project_options
    third_party::boost_asio
    third_party::spdlog
    third_party::pjsip
    protocols
)
target_precompile_headers(net PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/pch.hpp)

if(BUILD_TESTS)
    add_executable(net_tests tests/test_dns_resolver.cpp)
    add_subdirectory(rtp/tests)

    target_include_directories(net_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/src
    )

    target_link_libraries(net_tests PRIVATE
        net
        third_party::catch2
        third_party::spdlog
        third_party::boost_asio
        third_party::pjsip
    )

    add_test(NAME net_tests COMMAND net_tests)
endif()
