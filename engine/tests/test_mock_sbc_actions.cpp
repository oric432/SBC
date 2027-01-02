#include <catch2/catch_test_macros.hpp>

#include <optional>

#include "mock_sbc_actions.hpp"

using namespace SbcEngine;

TEST_CASE("Mock setup actions record calls and reset", "[sbc_mock]") {
    MockSetupActions actions;

    REQUIRE(actions.resolve_next_route().kind_ == RouteResolution::Kind::kFound);
    actions.start_exchange(RouteAttempt{.destination_ = "callee", .required_codec_ = std::nullopt});
    REQUIRE(actions.was_called("resolve_next_route"));
    REQUIRE(actions.was_called("start_exchange:callee"));

    actions.reset();
    REQUIRE_FALSE(actions.was_called("resolve_next_route"));
}

TEST_CASE("Mock dialog and options actions record calls", "[sbc_mock]") {
    MockDialogActions dialog_actions;
    dialog_actions.answer_reinvite("v=0\r\n", Leg::kCaller);
    REQUIRE(dialog_actions.was_called("answer_reinvite:5B"));

    MockOptionsActions options_actions;
    options_actions.send_options_response();
    REQUIRE(options_actions.was_called("send_options_response"));
}
