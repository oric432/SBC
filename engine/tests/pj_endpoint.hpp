#pragma once

#include <pjlib-util.h>
#include <pjsip.h>
#include <pjsip-ua/sip_replaces.h>

namespace SbcEngine {

// The parser needs a live endpoint, and PJSIP shares module objects across endpoints.
class PjEndpoint {
public:
    PjEndpoint() noexcept {
        pj_init();
        pjlib_util_init();
        pj_caching_pool_init(&caching_pool_, &pj_pool_factory_default_policy, 0);
        pjsip_endpt_create(&caching_pool_.factory, "extract_utils_test", &endpt_);
        pjsip_replaces_init_module(endpt_);
    }
    ~PjEndpoint() {
        if (endpt_ != nullptr) {
            pjsip_endpt_destroy(endpt_);
        }
        pj_caching_pool_destroy(&caching_pool_);
        pj_shutdown();
    }
    PjEndpoint(const PjEndpoint&) = delete;
    PjEndpoint& operator=(const PjEndpoint&) = delete;
    PjEndpoint(PjEndpoint&&) = delete;
    PjEndpoint& operator=(PjEndpoint&&) = delete;

    [[nodiscard]] pjsip_endpoint* get() const { return endpt_; }

private:
    pj_caching_pool caching_pool_{};
    pjsip_endpoint* endpt_ = nullptr;
};

} // namespace SbcEngine
