#include "options_probe.hpp"

#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <span>
#include <utility>

#include "core/utils/log.hpp"

namespace SbcEngine {

namespace {

constexpr std::size_t kMaxDnsHandlersPerPoll = 64;

void add_address(pjsip_server_addresses& addresses, const boost::asio::ip::udp::endpoint& endpoint) {
    if (addresses.count == PJSIP_MAX_RESOLVED_ADDRESSES) {
        return;
    }
    auto& entry = std::span{addresses.entry}.at(addresses.count++);
    entry.type = endpoint.address().is_v4() ? PJSIP_TRANSPORT_UDP : PJSIP_TRANSPORT_UDP6;
    entry.addr_len = static_cast<int>(endpoint.size());
    pj_memcpy(&entry.addr, endpoint.data(), endpoint.size());
}

} // namespace

void OptionsProbe::init(pjsip_endpoint* endpoint, pjsip_module* module, std::string identity) {
    endpoint_ = endpoint;
    module_ = module;
    identity_ = std::move(identity);
}

void OptionsProbe::send(
    const SipTarget& target,
    std::function<void(bool)> completion,
    std::chrono::milliseconds timeout) {
    if (endpoint_ == nullptr || target.address_.empty() || target.port_ <= 0 ||
        std::cmp_greater(target.port_, std::numeric_limits<std::uint16_t>::max()) ||
        timeout <= std::chrono::milliseconds::zero()) {
        completion(false);
        return;
    }

    auto host = target.address_;
    if (host.starts_with('[') && host.ends_with(']')) {
        host = host.substr(1, host.size() - 2);
    }
    boost::system::error_code error;
    const auto address = boost::asio::ip::make_address(host, error);
    if (error) {
        resolve(target, std::move(completion), timeout);
        return;
    }

    pjsip_server_addresses addresses{};
    add_address(addresses, {address, static_cast<unsigned short>(target.port_)});
    send_resolved(target, addresses, std::move(completion), timeout);
}

void OptionsProbe::resolve(
    const SipTarget& target,
    std::function<void(bool)> completion,
    std::chrono::milliseconds timeout) {
    const auto resolution_id = next_resolution_id_++;
    auto& pending = resolving_
                        .try_emplace(
                            resolution_id,
                            PendingResolution{
                                .resolver_ = boost::asio::ip::udp::resolver(dns_context_),
                                .timer_ = boost::asio::steady_timer(dns_context_, timeout),
                                .completion_ = std::move(completion),
                            })
                        .first->second;
    const auto deadline = pending.timer_.expiry();
    pending.timer_.async_wait([this, resolution_id](const boost::system::error_code& error) {
        if (!error) {
            const auto probe = resolving_.extract(resolution_id);
            if (!probe.empty()) {
                probe.mapped().resolver_.cancel();
                probe.mapped().completion_(false);
            }
        }
    });
    pending.resolver_.async_resolve(
        target.address_,
        std::to_string(target.port_),
        [this, resolution_id, target, deadline](
            const boost::system::error_code& error,
            const boost::asio::ip::udp::resolver::results_type& results) {
            const auto probe = resolving_.extract(resolution_id);
            if (probe.empty()) {
                return;
            }
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            if (error || remaining <= std::chrono::milliseconds::zero()) {
                probe.mapped().completion_(false);
                return;
            }
            pjsip_server_addresses addresses{};
            for (const auto& result : results) {
                add_address(addresses, result.endpoint());
            }
            if (addresses.count == 0) {
                probe.mapped().completion_(false);
                return;
            }
            send_resolved(target, addresses, std::move(probe.mapped().completion_), remaining);
        });
}

void OptionsProbe::poll() {
    dns_context_.restart();
    for (std::size_t handled = 0; handled < kMaxDnsHandlersPerPoll; ++handled) {
        if (dns_context_.poll_one() == 0) {
            break;
        }
    }
}

void OptionsProbe::send_resolved(
    const SipTarget& target,
    const pjsip_server_addresses& addresses,
    std::function<void(bool)> completion,
    std::chrono::milliseconds timeout) {
    auto destination = target.address_.contains(':') && !target.address_.starts_with('[')
                           ? std::format("sip:[{}]:{}", target.address_, target.port_)
                           : std::format("sip:{}:{}", target.address_, target.port_);
    const auto uri = pj_str(destination.data());
    const auto identity = pj_str(identity_.data());
    pjsip_tx_data* request = nullptr;
    auto status = pjsip_endpt_create_request(
        endpoint_,
        pjsip_get_options_method(),
        &uri,
        &identity,
        &uri,
        &identity,
        nullptr,
        -1,
        nullptr,
        &request);
    if (status != PJ_SUCCESS) {
        Log::sip()->warn("OPTIONS request creation failed ({})", status);
        completion(false);
        return;
    }

    // Supplying the destination addresses bypasses PJSIP's synchronous resolver.
    request->dest_info.addr = addresses;
    pj_strdup2(request->pool, &request->dest_info.name, target.address_.c_str());
    for (auto& entry : std::span{request->dest_info.addr.entry}.first(addresses.count)) {
        entry.name = request->dest_info.name;
    }

    pjsip_transaction* transaction = nullptr;
    status = pjsip_tsx_create_uac(module_, request, &transaction);
    if (status != PJ_SUCCESS) {
        pjsip_tx_data_dec_ref(request);
        Log::sip()->warn("OPTIONS transaction creation failed ({})", status);
        completion(false);
        return;
    }

    auto& probe = pending_.try_emplace(transaction, PendingProbe{.completion_ = std::move(completion)}).first->second;
    pj_timer_entry_init(&probe.timer_, 0, transaction, &OptionsProbe::on_timeout);
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(timeout);
    const pj_time_val delay{
        .sec = static_cast<long>(seconds.count()),
        .msec = static_cast<long>((timeout - seconds).count()),
    };
    status = pjsip_endpt_schedule_timer(endpoint_, &probe.timer_, &delay);
    if (status == PJ_SUCCESS) {
        status = pjsip_tsx_send_msg(transaction, request);
    }
    if (status != PJ_SUCCESS) {
        pjsip_tx_data_dec_ref(request);
        Log::sip()->warn("OPTIONS send failed ({})", status);
        pjsip_tsx_terminate(transaction, PJSIP_SC_SERVICE_UNAVAILABLE);
    }
}

void OptionsProbe::on_transaction_state(pjsip_transaction* transaction, const pjsip_event* event) {
    if (!pending_.contains(transaction)) {
        return;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) — PJSIP C event API
    if (event != nullptr && event->type == PJSIP_EVENT_TSX_STATE && event->body.tsx_state.type == PJSIP_EVENT_RX_MSG &&
        transaction->status_code >= PJSIP_SC_OK) {
        complete(transaction, true);
    }
    else if (transaction->state >= PJSIP_TSX_STATE_TERMINATED) {
        complete(transaction, false);
    }
}

void OptionsProbe::on_timeout(pj_timer_heap_t* /*heap*/, pj_timer_entry* entry) {
    pjsip_tsx_terminate(static_cast<pjsip_transaction*>(entry->user_data), PJSIP_SC_REQUEST_TIMEOUT);
}

void OptionsProbe::complete(pjsip_transaction* transaction, bool success) {
    const auto probe = pending_.extract(transaction);
    if (probe.empty()) {
        return;
    }
    if (pj_timer_entry_running(&probe.mapped().timer_) != PJ_FALSE) {
        pjsip_endpt_cancel_timer(transaction->endpt, &probe.mapped().timer_);
    }
    probe.mapped().completion_(success);
}

void OptionsProbe::shutdown() {
    endpoint_ = nullptr;
    while (!resolving_.empty()) {
        const auto probe = resolving_.extract(resolving_.begin());
        probe.mapped().resolver_.cancel();
        probe.mapped().completion_(false);
    }
    while (!pending_.empty()) {
        pjsip_tsx_terminate(pending_.begin()->first, PJSIP_SC_SERVICE_UNAVAILABLE);
    }
    module_ = nullptr;
}

} // namespace SbcEngine
