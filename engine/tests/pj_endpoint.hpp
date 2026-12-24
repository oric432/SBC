#pragma once

#include <memory>

#include <catch2/catch_test_macros.hpp>
#include <pjlib-util.h>
#include <pjsip.h>
#include <pjsip-ua/sip_replaces.h>

namespace SbcEngine {

struct PjRuntime {
    PjRuntime() { REQUIRE(pj_init() == PJ_SUCCESS); }
    ~PjRuntime() { pj_shutdown(); }
    PjRuntime(const PjRuntime&) = delete;
    PjRuntime& operator=(const PjRuntime&) = delete;
    PjRuntime(PjRuntime&&) = delete;
    PjRuntime& operator=(PjRuntime&&) = delete;
};

struct PjCachingPool {
    PjCachingPool() {
        pj_caching_pool_init(&storage_, &pj_pool_factory_default_policy, 0);
        pool_.reset(&storage_);
        REQUIRE(storage_.lock != nullptr);
    }

    [[nodiscard]] pj_pool_factory* factory() { return &storage_.factory; }

private:
    PjRuntime runtime_;
    pj_caching_pool storage_{};
    std::unique_ptr<pj_caching_pool, decltype(&pj_caching_pool_destroy)> pool_{nullptr, &pj_caching_pool_destroy};
};

// The parser needs a live endpoint, and PJSIP shares module objects across endpoints.
class PjEndpoint {
public:
    explicit PjEndpoint(const char* name = "extract_utils_test") {
        REQUIRE(pjlib_util_init() == PJ_SUCCESS);
        pjsip_endpoint* endpoint = nullptr;
        REQUIRE(pjsip_endpt_create(caching_pool_.factory(), name, &endpoint) == PJ_SUCCESS);
        endpt_.reset(endpoint);
        REQUIRE(endpt_ != nullptr);
        REQUIRE(pjsip_replaces_init_module(endpt_.get()) == PJ_SUCCESS);
    }
    ~PjEndpoint() = default;
    PjEndpoint(const PjEndpoint&) = delete;
    PjEndpoint& operator=(const PjEndpoint&) = delete;
    PjEndpoint(PjEndpoint&&) = delete;
    PjEndpoint& operator=(PjEndpoint&&) = delete;

    [[nodiscard]] pjsip_endpoint* get() const { return endpt_.get(); }

private:
    PjCachingPool caching_pool_;
    std::unique_ptr<pjsip_endpoint, decltype(&pjsip_endpt_destroy)> endpt_{nullptr, &pjsip_endpt_destroy};
};

} // namespace SbcEngine
