#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/steady_timer.hpp>

namespace SbcEngine {

// Owns DNS lookups and deadlines with completions driven by the caller's polling thread.
class DnsResolver {
public:
    using ResolveCompletion = std::function<void(
        const boost::system::error_code&,
        const std::vector<boost::asio::ip::udp::endpoint>&,
        std::chrono::milliseconds)>;

    DnsResolver() = default;
    ~DnsResolver();
    DnsResolver(const DnsResolver&) = delete;
    DnsResolver& operator=(const DnsResolver&) = delete;
    DnsResolver(DnsResolver&&) = delete;
    DnsResolver& operator=(DnsResolver&&) = delete;

    // Drive all operations on one thread; numeric addresses complete synchronously.
    void resolve(
        const std::string& host,
        std::uint16_t port,
        std::chrono::milliseconds timeout,
        ResolveCompletion completion);

    void poll();
    void cancel_all();

private:
    struct PendingResolution {
        boost::asio::ip::udp::resolver resolver_;
        boost::asio::steady_timer timer_;
        ResolveCompletion completion_;
    };

    void complete(
        std::uint64_t resolution_id,
        boost::system::error_code error,
        const std::vector<boost::asio::ip::udp::endpoint>& endpoints);

    boost::asio::io_context context_;
    std::uint64_t next_resolution_id_ = 0;
    std::unordered_map<std::uint64_t, PendingResolution> resolving_;
};

} // namespace SbcEngine
