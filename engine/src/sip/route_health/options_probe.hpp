#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <pjsip.h>

#include "sip/route_health/target_health_tracker.hpp"

namespace SbcEngine {

class PjsipStack;

// Checks endpoint reachability via OPTIONS with nonblocking DNS, driven solely by the SIP thread.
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
    void poll();

private:
    friend class PjsipStack;
    OptionsProbe() = default;

    struct PendingProbe {
        std::function<void(bool)> completion_;
        pj_timer_entry timer_{};
    };

    struct PendingResolution {
        boost::asio::ip::udp::resolver resolver_;
        boost::asio::steady_timer timer_;
        std::function<void(bool)> completion_;
    };

    void init(pjsip_endpoint* endpoint, pjsip_module* module, std::string identity);
    void shutdown();
    void send_resolved(
        const SipTarget& target,
        const pjsip_server_addresses& addresses,
        std::function<void(bool)> completion,
        std::chrono::milliseconds timeout);
    void resolve(const SipTarget& target, std::function<void(bool)> completion, std::chrono::milliseconds timeout);
    void complete(pjsip_transaction* transaction, bool success);
    static void on_timeout(pj_timer_heap_t* heap, pj_timer_entry* entry);

    pjsip_endpoint* endpoint_ = nullptr;
    pjsip_module* module_ = nullptr;
    std::string identity_;
    boost::asio::io_context dns_context_;
    std::uint64_t next_resolution_id_ = 0;
    std::unordered_map<std::uint64_t, PendingResolution> resolving_;
    std::unordered_map<pjsip_transaction*, PendingProbe> pending_;
};

} // namespace SbcEngine
