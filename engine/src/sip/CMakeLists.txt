add_library(sip STATIC
    stack/pjsip_init.cpp
    stack/sdp.cpp
    stack/inv_session.cpp
    call/call_manager.cpp
    call/call_session.cpp
    call/outbound_attempt_timer.cpp
    call/offer_answer_exchange.cpp
    call/setup_actions.cpp
    call/dialog_actions.cpp
    call/handlers/bye_handler.cpp
    call/handlers/mid_dialog_offer.cpp
    call/handlers/reinvite_handler.cpp
    call/handlers/refer_handler.cpp
    call/handlers/update_handler.cpp
    call/offer_answer_actions.cpp
    router/message_router.cpp
    ingress/sip_ingress_handler.cpp
    ingress/sip_request_validation.cpp
    router/sip_request_actions.cpp
    router/extract_utils.cpp
    ingress/source_rate_limiter.cpp
    route_table/routes_store.cpp
    route_health/target_health_tracker.cpp
    route_health/target_health_monitor.cpp
    route_health/options_probe.cpp
    registrar/binding_store.cpp
    registrar/users_store.cpp
    registrar/registrar_actions.cpp
    registrar/auth/register_authenticator.cpp
    registrar/auth/register_auth_lockout_tracker.cpp
    sm/sm_runner.cpp
    sm/options_actions.cpp
    route_table/dial_pattern.cpp
)
target_include_directories(sip PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(sip PUBLIC
    project_options
    sbc_core
    metrics
    net
    protocols
    third_party::pjsip
    third_party::boost_sml
    third_party::boost_asio
    third_party::boost_multi_index
    third_party::boost_system
    third_party::glaze
)
target_precompile_headers(sip PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/pch.hpp)

if(BUILD_TESTS)
    add_executable(sip_tests
        call/handlers/tests/test_mid_dialog_offer.cpp
        call/tests/test_call_capacity.cpp
        call/tests/call_session_test_access.hpp
        ${CMAKE_SOURCE_DIR}/tests/ingress_test.hpp
        ${CMAKE_SOURCE_DIR}/tests/pj_endpoint.hpp
        ${CMAKE_SOURCE_DIR}/tests/sip_test_utils.hpp
        registrar/tests/test_binding_store.cpp
        registrar/tests/test_registrar_actions.cpp
        route_table/tests/test_routes_store.cpp
        route_health/tests/test_target_health.cpp
        router/tests/test_extract_utils.cpp
        ingress/tests/test_source_rate_limiter.cpp
        sm/tests/test_setup_sm.cpp
        sm/tests/test_dialog_sm.cpp
        sm/tests/test_offer_answer_sm.cpp
        sm/tests/test_options_sm.cpp
        stack/tests/test_sdp.cpp
    )

    # Enable template instantiations for test types in state machine implementations
    target_compile_definitions(sip_tests PRIVATE __INCLUDE_MOCK_ACTIONS__)
    target_compile_definitions(sip_tests PRIVATE
        SBC_RULE_MATCH_VECTORS_PATH=\"${CMAKE_SOURCE_DIR}/../schemas/b2bua/rule_match_vectors.json\"
    )

    target_precompile_headers(sip_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/src/sip/pch.hpp
    )

    target_include_directories(sip_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/sip
        ${CMAKE_SOURCE_DIR}/tests
    )

    target_link_libraries(sip_tests PRIVATE
        sip
        metrics
        third_party::catch2
        third_party::spdlog
        third_party::boost_asio
    )

    add_test(NAME sip_tests COMMAND sip_tests)
endif()
