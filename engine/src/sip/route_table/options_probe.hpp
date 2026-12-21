#pragma once

#include <chrono>
#include <functional>
#include <string>
#include <unordered_map>

#include <pjsip.h>

#include "sip/route_table/target_health_tracker.hpp"

namespace SbcEngine {

class PjsipStack;

// All operations and completions run on the SIP thread.
class OptionsProbe {
public:
    OptionsProbe(const OptionsProbe&) = delete;
    OptionsProbe& operator=(const OptionsProbe&) = delete;
    OptionsProbe(OptionsProbe&&) = delete;
    OptionsProbe& operator=(OptionsProbe&&) = delete;

    // Completion may run synchronously and must remain valid through stack shutdown.
    void send(
        const SipTarget& target,
        std::function<void(bool)> completion,
        std::chrono::milliseconds timeout = kTargetProbeTimeout);

    void on_transaction_state(pjsip_transaction* transaction, const pjsip_event* event);

private:
    friend class PjsipStack;
    OptionsProbe() = default;

    struct PendingProbe {
        std::function<void(bool)> completion_;
        pj_timer_entry timer_{};
    };

    void init(pjsip_endpoint* endpoint, pjsip_module* module, std::string identity);
    void shutdown();
    void complete(pjsip_transaction* transaction, bool success);
    static void on_timeout(pj_timer_heap_t* heap, pj_timer_entry* entry);

    pjsip_endpoint* endpoint_ = nullptr;
    pjsip_module* module_ = nullptr;
    std::string identity_;
    std::unordered_map<pjsip_transaction*, PendingProbe> pending_;
};

} // namespace SbcEngine
