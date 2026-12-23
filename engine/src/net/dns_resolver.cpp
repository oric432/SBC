#include "dns_resolver.hpp"

#include <cstddef>
#include <utility>

namespace SbcEngine {

namespace {

constexpr std::size_t kMaxDnsHandlersPerPoll = 64;

} // namespace

DnsResolver::~DnsResolver() = default;

void DnsResolver::resolve(
    const std::string& host,
    std::uint16_t port,
    std::chrono::milliseconds timeout,
    ResolveCompletion completion) {
    if (host.empty() || port == 0 || timeout <= std::chrono::milliseconds::zero()) {
        completion(boost::asio::error::invalid_argument, {}, {});
        return;
    }

    const auto numeric_host = host.starts_with('[') && host.ends_with(']') ? host.substr(1, host.size() - 2) : host;
    boost::system::error_code error;
    const auto address = boost::asio::ip::make_address(numeric_host, error);
    if (!error) {
        completion({}, {{address, port}}, timeout);
        return;
    }

    const auto resolution_id = next_resolution_id_++;
    auto& pending = resolving_
                        .try_emplace(
                            resolution_id,
                            PendingResolution{
                                .resolver_ = boost::asio::ip::udp::resolver(context_),
                                .timer_ = boost::asio::steady_timer(context_, timeout),
                                .completion_ = std::move(completion),
                            })
                        .first->second;
    pending.timer_.async_wait([this, resolution_id](const boost::system::error_code& timer_error) {
        if (!timer_error) {
            complete(resolution_id, boost::asio::error::timed_out, {});
        }
    });
    pending.resolver_.async_resolve(
        host,
        std::to_string(port),
        [this, resolution_id](
            const boost::system::error_code& resolve_error,
            const boost::asio::ip::udp::resolver::results_type& results) {
            std::vector<boost::asio::ip::udp::endpoint> endpoints;
            endpoints.reserve(results.size());
            for (const auto& result : results) {
                endpoints.push_back(result.endpoint());
            }
            complete(resolution_id, resolve_error, endpoints);
        });
}

void DnsResolver::complete(
    std::uint64_t resolution_id,
    boost::system::error_code error,
    const std::vector<boost::asio::ip::udp::endpoint>& endpoints) {
    const auto resolution = resolving_.extract(resolution_id);
    if (resolution.empty()) {
        return;
    }
    auto& pending = resolution.mapped();
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        pending.timer_.expiry() - std::chrono::steady_clock::now());
    if (!error && remaining <= std::chrono::milliseconds::zero()) {
        error = boost::asio::error::timed_out;
    }
    pending.resolver_.cancel();
    if (error) {
        pending.completion_(error, {}, {});
        return;
    }
    pending.completion_({}, endpoints, remaining);
}

void DnsResolver::poll() {
    context_.restart();
    for (std::size_t handled = 0; handled < kMaxDnsHandlersPerPoll; ++handled) {
        if (context_.poll_one() == 0) {
            break;
        }
    }
}

void DnsResolver::cancel_all() {
    while (!resolving_.empty()) {
        complete(resolving_.begin()->first, boost::asio::error::operation_aborted, {});
    }
}

} // namespace SbcEngine
