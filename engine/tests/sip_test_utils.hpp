#pragma once

#include <cstring>
#include <memory>
#include <string>

#include "pj_endpoint.hpp"

namespace SbcEngine {

inline constexpr pj_size_t kPoolInitial = 4096;
inline constexpr pj_size_t kPoolIncrement = 4096;

class ScopedPool {
public:
    ScopedPool()
        : pool_(
              pjsip_endpt_create_pool(endpoint_.get(), "extract_utils_test_pool", kPoolInitial, kPoolIncrement),
              &pj_pool_release) {
        REQUIRE(pool_ != nullptr);
    }
    ~ScopedPool() = default;
    ScopedPool(const ScopedPool&) = delete;
    ScopedPool& operator=(const ScopedPool&) = delete;
    ScopedPool(ScopedPool&&) = delete;
    ScopedPool& operator=(ScopedPool&&) = delete;

    [[nodiscard]] pj_pool_t* get() const { return pool_.get(); }
    [[nodiscard]] pjsip_endpoint* endpoint() const { return endpoint_.get(); }

private:
    PjEndpoint endpoint_;
    std::unique_ptr<pj_pool_t, decltype(&pj_pool_release)> pool_;
};

// Keep the raw SIP buffer in the pool because PJSIP stores views into it.
inline pjsip_rx_data parse_rdata(pj_pool_t* pool, const std::string& raw) {
    pjsip_rx_data rdata{};
    rdata.tp_info.pool = pool;
    auto* buf = static_cast<char*>(pj_pool_alloc(pool, raw.size() + 1));
    std::memcpy(buf, raw.c_str(), raw.size() + 1);
    rdata.msg_info.msg_buf = buf;
    rdata.msg_info.len = static_cast<int>(raw.size());
    pjsip_parse_rdata(buf, raw.size(), &rdata);
    return rdata;
}

inline constexpr const char* kInviteWithSdp = "INVITE sip:bob@example.com SIP/2.0\r\n"
                                              "Via: SIP/2.0/UDP 127.0.0.1:5060;branch=z9hG4bKabc123\r\n"
                                              "Max-Forwards: 70\r\n"
                                              "To: <sip:bob@example.com>\r\n"
                                              "From: <sip:alice@example.com>;tag=abc\r\n"
                                              "Call-ID: abc123@127.0.0.1\r\n"
                                              "CSeq: 1 INVITE\r\n"
                                              "Content-Type: application/sdp\r\n"
                                              "Content-Length: 5\r\n"
                                              "\r\n"
                                              "v=0\r\n";

} // namespace SbcEngine
