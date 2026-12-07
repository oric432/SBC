#include "media_bridge.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <system_error>
#include <utility>
#include <boost/asio/error.hpp>
#include <boost/asio/post.hpp>

#ifndef RTPCPP_USE_BOOST_ASIO
    #define RTPCPP_USE_BOOST_ASIO
#endif
#include "rtp_cpp.hpp"

#include "core/utils/log.hpp"
#include "net/rtp/dtmf_pt_relay.hpp"
#include "net/rtp/transcode_session.hpp"

namespace SbcEngine {

using namespace RtpCpp;

namespace {
constexpr auto kSourceRejectionLogInterval = std::chrono::seconds(1);

constexpr RelayLeg opposite(RelayLeg leg) {
    return leg == RelayLeg::kLegA ? RelayLeg::kLegB : RelayLeg::kLegA;
}

bool is_operation_aborted(const std::error_code& err) {
    return err == boost::asio::error::make_error_code(boost::asio::error::operation_aborted);
}
} // namespace

std::string_view to_string(RelayLeg leg) {
    switch (leg) {
    case RelayLeg::kLegA: return "leg_a";
    case RelayLeg::kLegB: return "leg_b";
    }
    return "unknown_leg";
}

std::string_view to_string(RelayOp operation) {
    switch (operation) {
    case RelayOp::kReceive: return "receive";
    case RelayOp::kSend: return "send";
    }
    return "unknown_op";
}

struct MediaBridge::Impl {
    explicit Impl(const boost::asio::any_io_executor& executor)
        : executor_(executor)
        , session_a_(make_raw_rtp_session(executor))
        , session_b_(make_raw_rtp_session(executor))
        , last_packet_time_(std::chrono::steady_clock::now()) {}

    // The single-threaded RTP executor serializes media updates and relay callbacks.
    boost::asio::any_io_executor executor_;
    RtpSession<BasicRawRtpSender> session_a_;
    RtpSession<BasicRawRtpSender> session_b_;

    struct LegMedia {
        std::optional<boost::asio::ip::udp::endpoint> endpoint_;
        LegFlow flow_;
        std::optional<boost::asio::ip::address> allowed_source_ip_;
        std::optional<unsigned short> source_port_;
        SourceValidationCounters source_validation_counters_;
        std::optional<std::chrono::steady_clock::time_point> last_source_rejection_log_;

        [[nodiscard]] bool validate_source(RelayLeg leg, const boost::asio::ip::udp::endpoint& source) {
            if (allowed_source_ip_ != source.address()) {
                ++source_validation_counters_.ip_mismatches_;
            }
            else if (source_port_ && *source_port_ != source.port()) {
                ++source_validation_counters_.port_mismatches_;
            }
            else {
                return true;
            }

            const auto now = std::chrono::steady_clock::now();
            if (!last_source_rejection_log_ || now - *last_source_rejection_log_ >= kSourceRejectionLogInterval) {
                last_source_rejection_log_ = now;
                Log::rtp()->warn(
                    "media bridge: rejected RTP source on {} (IP mismatches: {}, port mismatches: {})",
                    to_string(leg),
                    source_validation_counters_.ip_mismatches_,
                    source_validation_counters_.port_mismatches_);
            }
            return false;
        }
    };

    LegMedia leg_a_media_;
    LegMedia leg_b_media_;

    std::atomic<std::shared_ptr<boost::asio::ip::udp::endpoint>> requested_a_;
    std::atomic<std::shared_ptr<boost::asio::ip::udp::endpoint>> requested_b_;

    [[nodiscard]] const LegMedia& media(RelayLeg leg) const {
        return leg == RelayLeg::kLegA ? leg_a_media_ : leg_b_media_;
    }

    [[nodiscard]] bool relay_allowed(RelayLeg src_leg) const {
        return media(src_leg).flow_.can_send_ && media(opposite(src_leg)).flow_.can_receive_;
    }

    MediaBridgeErrorHandler error_handler_;
    std::atomic<std::chrono::steady_clock::time_point> last_packet_time_;

    // Each leg's telephone-event PT, set by configure_legs() unconditionally
    // (unlike transcode_session_ below) — the DTMF-PT check runs on every
    // call, passthrough included, so it can't depend on whether the call is
    // transcoding (issue #177).
    std::optional<std::uint8_t> leg_a_dtmf_pt_;
    std::optional<std::uint8_t> leg_b_dtmf_pt_;

    // Engaged only while the two legs' codecs differ; written solely via
    // configure_legs()'s posted swap, read by process_packet(). shared_ptr
    // (not optional): process_packet() keeps a copy alive through its
    // send's completion, so a concurrent configure_legs() swap can never
    // free the TranscodedRtpStream send buffer an in-flight async_send_pkt
    // still points at (that send is zero-copy into it).
    std::shared_ptr<TranscodeSession> transcode_session_;

    // Set by close()'s posted task, before it closes either socket. Checked
    // first in both re-arm sites below so a completion that fires once the
    // bridge is tearing down never re-arms listen() on an already-closed
    // socket — see close()'s doc comment for why that specific ordering
    // matters (issue #208).
    bool closing_ = false;

    // Set by start_bridge_loop()'s posted task the first time it actually
    // runs. Confined to this executor like closing_, so a second
    // start_bridge_loop() call (issue #214: arming early on a provisional,
    // then again on the following 200 OK) is a safe no-op instead of a
    // second outstanding async_receive_pkt() tearing the shared rx buffer.
    bool loop_started_ = false;

    // Track each receive loop separately because its destination can arrive late.
    bool leg_a_rx_armed_ = false;
    bool leg_b_rx_armed_ = false;

    // Receive/error-handling/re-arm loop; `process` is a function pointer
    // (never a closure) so re-arming just means calling listen() again.
    template <typename ProcessPacket>
    static void listen(
        std::shared_ptr<MediaBridge> self,
        RelayLeg src_leg,
        RtpSession<BasicRawRtpSender>& src,
        RtpSession<BasicRawRtpSender>& dst,
        boost::asio::ip::udp::endpoint& dst_ep,
        ProcessPacket process) {
        src.receiver().async_receive_pkt([self = std::move(self), src_leg, &src, &dst, &dst_ep, process](
                                             const RtpPacketView& pkt,
                                             const boost::asio::ip::udp::endpoint& src_ep,
                                             const std::error_code& err) mutable {
            if (self->impl_->closing_) {
                return;
            }
            if (err) {
                if (is_operation_aborted(err)) {
                    return;
                }
                if (self->impl_->error_handler_) {
                    self->impl_->error_handler_(src_leg, RelayOp::kReceive, err);
                }
                // Nothing to relay this iteration (the packet is not valid), but
                // keep the loop alive so a transient error doesn't permanently
                // kill the relay for the rest of the call.
                listen(std::move(self), src_leg, src, dst, dst_ep, process);
                return;
            }

            auto& impl = *self->impl_;
            auto& media = src_leg == RelayLeg::kLegA ? impl.leg_a_media_ : impl.leg_b_media_;
            if (!media.validate_source(src_leg, src_ep) || !impl.relay_allowed(src_leg)) {
                listen(std::move(self), src_leg, src, dst, dst_ep, process);
                return;
            }

            if (!media.source_port_) {
                media.source_port_ = src_ep.port();
            }
            process(std::move(self), src_leg, src, dst, dst_ep, pkt);
        });
    }

    // Completion handler for every send a relay direction issues: report a
    // real failure via error_handler_, then re-arm listen() for the next
    // packet — unless the send was aborted (the socket is going away), in
    // which case the loop simply stops rather than listening on it again.
    template <typename ProcessPacket>
    static auto send_completion(
        std::shared_ptr<MediaBridge> self,
        RelayLeg src_leg,
        RtpSession<BasicRawRtpSender>& src,
        RtpSession<BasicRawRtpSender>& dst,
        boost::asio::ip::udp::endpoint& dst_ep,
        ProcessPacket process) {
        return [self, src_leg, &src, &dst, &dst_ep, process](
                   std::size_t /*bytes_sent*/,
                   const std::error_code& send_err) mutable {
            if (self->impl_->closing_) {
                return;
            }
            if (send_err) {
                if (is_operation_aborted(send_err)) {
                    return;
                }
                if (self->impl_->error_handler_) {
                    self->impl_->error_handler_(opposite(src_leg), RelayOp::kSend, send_err);
                }
            }
            listen(std::move(self), src_leg, src, dst, dst_ep, process);
        };
    }

    // Passthrough vs. transcoding is decided per packet, so configure_legs()
    // can swap transcode_session_ underneath a running loop.
    static void process_packet(
        std::shared_ptr<MediaBridge> self,
        RelayLeg src_leg,
        RtpSession<BasicRawRtpSender>& src,
        RtpSession<BasicRawRtpSender>& dst,
        boost::asio::ip::udp::endpoint& dst_ep,
        const RtpPacketView& pkt) {
        Impl& impl = *self->impl_;
        const bool from_leg_a = src_leg == RelayLeg::kLegA;

        const auto rearm_receive_loop = [&]() {
            listen(std::move(self), src_leg, src, dst, dst_ep, &Impl::process_packet);
        };

        impl.last_packet_time_.store(std::chrono::steady_clock::now(), std::memory_order_relaxed);

        const auto src_dtmf_pt = from_leg_a ? impl.leg_a_dtmf_pt_ : impl.leg_b_dtmf_pt_;
        const auto dst_dtmf_pt = from_leg_a ? impl.leg_b_dtmf_pt_ : impl.leg_a_dtmf_pt_;
        const auto dtmf = relay_dtmf_pt(pkt, src_dtmf_pt, dst_dtmf_pt);

        if (dtmf.outcome_ == DtmfRelayOutcome::kDropUnmapped) {
            Log::rtp()->trace(
                "media bridge: dropping DTMF packet with no destination PT mapping on {}",
                to_string(src_leg));
            rearm_receive_loop();
            return;
        }

        auto on_sent = send_completion(self, src_leg, src, dst, dst_ep, &Impl::process_packet);

        // Copied, not referenced: a configure_legs() swap posted from the SIP
        // thread can run on this executor between this send and its
        // completion, so the completion handler below carries this copy to
        // keep the TranscodeSession (and the send buffer async_send_pkt
        // points into) alive regardless of what impl.transcode_session_
        // gets reassigned to in the meantime.
        const std::shared_ptr<TranscodeSession> session = impl.transcode_session_;
        if (!session) {
            dst.sender().async_send_pkt(pkt.packet(), dst_ep, std::move(on_sent));
            return;
        }

        auto keep_session_alive = [session, on_sent = std::move(on_sent)](
                                      std::size_t bytes_sent,
                                      const std::error_code& err) mutable { on_sent(bytes_sent, err); };

        auto& out_stream = from_leg_a ? session->stream_towards_b() : session->stream_towards_a();

        if (dtmf.outcome_ == DtmfRelayOutcome::kRelay) {
            out_stream.send_dtmf(
                dtmf.payload_type_,
                pkt.payload(),
                pkt.get_header().is_marked_,
                dst_ep,
                std::move(keep_session_alive));
            return;
        }

        auto transcoded = from_leg_a ? session->transcoder().transcode_a_to_b(pkt.payload())
                                     : session->transcoder().transcode_b_to_a(pkt.payload());
        if (!transcoded) {
            Log::rtp()->trace(
                "media bridge: dropping untranscodable packet on {} ({} bytes)",
                to_string(src_leg),
                pkt.payload().size());
            rearm_receive_loop();
            return;
        }

        out_stream
            .send_audio(transcoded->encoded_, transcoded->timestamp_delta_, dst_ep, std::move(keep_session_alive));
    }

    // A destination can become known before or after the relay starts.
    static void arm_pending_legs(const std::shared_ptr<MediaBridge>& self) {
        if (!self->impl_->loop_started_ || self->impl_->closing_) {
            return;
        }
        if (!self->impl_->leg_a_rx_armed_ && self->impl_->leg_b_media_.endpoint_) {
            self->impl_->leg_a_rx_armed_ = true;
            listen(
                self,
                RelayLeg::kLegA,
                self->impl_->session_a_,
                self->impl_->session_b_,
                *self->impl_->leg_b_media_.endpoint_,
                &Impl::process_packet);
        }
        if (!self->impl_->leg_b_rx_armed_ && self->impl_->leg_a_media_.endpoint_) {
            self->impl_->leg_b_rx_armed_ = true;
            listen(
                self,
                RelayLeg::kLegB,
                self->impl_->session_b_,
                self->impl_->session_a_,
                *self->impl_->leg_a_media_.endpoint_,
                &Impl::process_packet);
        }
    }
};

MediaBridge::MediaBridge(const boost::asio::any_io_executor& executor)
    : impl_(std::make_unique<Impl>(executor)) {}

MediaBridge::~MediaBridge() = default;

std::expected<unsigned short, std::error_code> MediaBridge::bind_leg_a() {
    auto err = impl_->session_a_.bind("0.0.0.0", 0);
    if (!err) {
        return std::unexpected(err.error());
    }
    auto endpoint = impl_->session_a_.receiver().local_endpoint();
    if (!endpoint) {
        return std::unexpected(endpoint.error());
    }
    return endpoint->port();
}

std::expected<unsigned short, std::error_code> MediaBridge::bind_leg_b() {
    auto err = impl_->session_b_.bind("0.0.0.0", 0);
    if (!err) {
        return std::unexpected(err.error());
    }
    auto endpoint = impl_->session_b_.receiver().local_endpoint();
    if (!endpoint) {
        return std::unexpected(endpoint.error());
    }
    return endpoint->port();
}

std::expected<unsigned short, std::error_code> MediaBridge::leg_a_port() const {
    auto endpoint = impl_->session_a_.receiver().local_endpoint();
    if (!endpoint) {
        return std::unexpected(endpoint.error());
    }
    return endpoint->port();
}

std::expected<unsigned short, std::error_code> MediaBridge::leg_b_port() const {
    auto endpoint = impl_->session_b_.receiver().local_endpoint();
    if (!endpoint) {
        return std::unexpected(endpoint.error());
    }
    return endpoint->port();
}

void MediaBridge::set_remote_leg_a(const std::string& addr, unsigned short port) {
    set_remote_endpoint(RelayLeg::kLegA, addr, port);
}

void MediaBridge::set_remote_leg_b(const std::string& addr, unsigned short port) {
    set_remote_endpoint(RelayLeg::kLegB, addr, port);
}

void MediaBridge::retarget_remote_leg_a(const std::string& addr, unsigned short port) {
    set_remote_endpoint(RelayLeg::kLegA, addr, port);
}

void MediaBridge::retarget_remote_leg_b(const std::string& addr, unsigned short port) {
    set_remote_endpoint(RelayLeg::kLegB, addr, port);
}

void MediaBridge::set_negotiated_leg_media(
    RelayLeg leg,
    const std::string& addr,
    unsigned short port,
    LegFlow flow,
    bool codec_changed) {
    set_remote_endpoint(leg, addr, port, flow, codec_changed);
}

void MediaBridge::set_remote_endpoint(
    RelayLeg leg,
    const std::string& addr,
    unsigned short port,
    std::optional<LegFlow> negotiated_flow,
    bool codec_changed) {
    if (negotiated_flow && (port == 0 || addr.empty())) {
        update_leg_media(leg, std::nullopt, LegFlow{.can_send_ = false, .can_receive_ = false}, codec_changed, true);
        return;
    }
    boost::system::error_code error;
    const auto address = boost::asio::ip::make_address(addr, error);
    if (error) {
        Log::rtp()->warn("media bridge: invalid remote address for {}: {}", to_string(leg), error.message());
        if (negotiated_flow) {
            set_leg_media_flow(leg, *negotiated_flow, codec_changed);
        }
        return;
    }

    if (negotiated_flow && address.is_unspecified()) {
        update_leg_media(leg, std::nullopt, LegFlow{.can_send_ = false, .can_receive_ = false}, codec_changed, true);
        return;
    }

    auto endpoint = std::make_shared<boost::asio::ip::udp::endpoint>(address, port);
    update_leg_media(leg, *endpoint, negotiated_flow, codec_changed);
    auto& requested = leg == RelayLeg::kLegA ? impl_->requested_a_ : impl_->requested_b_;
    requested.store(std::move(endpoint), std::memory_order_release);
}

void MediaBridge::set_leg_media_flow(RelayLeg leg, LegFlow flow, bool codec_changed) {
    update_leg_media(leg, std::nullopt, flow, codec_changed);
}

void MediaBridge::update_leg_media(
    RelayLeg leg,
    const std::optional<boost::asio::ip::udp::endpoint>& endpoint,
    std::optional<LegFlow> flow,
    bool codec_changed,
    bool clear_source) {
    boost::asio::post(impl_->executor_, [self = shared_from_this(), leg, endpoint, flow, codec_changed, clear_source] {
        auto& media = leg == RelayLeg::kLegA ? self->impl_->leg_a_media_ : self->impl_->leg_b_media_;
        auto allowed_source_ip = media.allowed_source_ip_;
        if (clear_source || (endpoint && endpoint->address().is_unspecified())) {
            allowed_source_ip.reset();
        }
        else if (endpoint) {
            allowed_source_ip = endpoint->address();
        }
        // Codec or DTMF payload changes can require a new latch at the same endpoint and media direction.
        if (codec_changed || clear_source || allowed_source_ip != media.allowed_source_ip_ ||
            (endpoint && endpoint != media.endpoint_) ||
            (flow && (flow->can_send_ != media.flow_.can_send_ || flow->can_receive_ != media.flow_.can_receive_))) {
            media.source_port_.reset();
        }
        media.allowed_source_ip_ = std::move(allowed_source_ip);
        if (flow) {
            media.flow_ = *flow;
        }
        if (endpoint) {
            media.endpoint_ = *endpoint;
            Impl::arm_pending_legs(self);
        }
    });
}

std::optional<boost::asio::ip::udp::endpoint> MediaBridge::remote_leg_a() const {
    const auto endpoint = impl_->requested_a_.load(std::memory_order_acquire);
    if (!endpoint) {
        return std::nullopt;
    }
    return *endpoint;
}

std::optional<boost::asio::ip::udp::endpoint> MediaBridge::remote_leg_b() const {
    const auto endpoint = impl_->requested_b_.load(std::memory_order_acquire);
    if (!endpoint) {
        return std::nullopt;
    }
    return *endpoint;
}

SourceValidationCounters MediaBridge::source_validation_counters(RelayLeg leg) const {
    return impl_->media(leg).source_validation_counters_;
}

void MediaBridge::set_error_handler(MediaBridgeErrorHandler handler) {
    impl_->error_handler_ = std::move(handler);
}

std::chrono::steady_clock::time_point MediaBridge::last_packet_time() const {
    return impl_->last_packet_time_.load(std::memory_order_relaxed);
}

void MediaBridge::reset_inactivity_baseline() {
    impl_->last_packet_time_.store(std::chrono::steady_clock::now(), std::memory_order_relaxed);
}

VoidResult MediaBridge::configure_legs(PjmediaEndpoint& endpoint, LegCodec leg_a, LegCodec leg_b) {
    std::shared_ptr<TranscodeSession> session;
    if (leg_a.audio_.name_ != leg_b.audio_.name_) {
        auto opened = TranscodeSession::open(
            endpoint,
            leg_a.audio_,
            leg_b.audio_,
            impl_->session_a_.sender(),
            impl_->session_b_.sender());
        if (!opened) {
            return std::unexpected(opened.error());
        }
        session = std::make_shared<TranscodeSession>(std::move(*opened));
    }

    // A plain assignment, not reset()-then-emplace(): the old session (if
    // any) stays alive under any copy process_packet() is still holding for
    // an in-flight send, released only once that send's completion runs.
    boost::asio::post(
        impl_->executor_,
        [self = shared_from_this(),
         session = std::move(session),
         a_pt = leg_a.dtmf_pt_,
         b_pt = leg_b.dtmf_pt_]() mutable {
            self->impl_->leg_a_dtmf_pt_ = a_pt;
            self->impl_->leg_b_dtmf_pt_ = b_pt;
            self->impl_->transcode_session_ = std::move(session);
        });
    return {};
}

void MediaBridge::start_bridge_loop() {
    // Written unconditionally and directly (not posted): matches the
    // existing contract that the SIP thread may write this before the loop
    // is even armed (see last_packet_time()'s doc comment), and a repeat
    // call re-marking "just armed" on an already-running relay is harmless.
    impl_->last_packet_time_.store(std::chrono::steady_clock::now(), std::memory_order_relaxed);

    boost::asio::post(impl_->executor_, [self = shared_from_this()] {
        if (self->impl_->loop_started_ || self->impl_->closing_) {
            return;
        }
        self->impl_->loop_started_ = true;
        Impl::arm_pending_legs(self);
    });
}

void MediaBridge::close() {
    boost::asio::post(impl_->executor_, [self = shared_from_this()] {
        // Set before closing so a completion already queued behind this task
        // on the executor sees the bridge tearing down and skips re-arming,
        // rather than hitting a synchronous bad_descriptor from the socket
        // this closes next.
        self->impl_->closing_ = true;
        if (auto res = self->impl_->session_a_.close(); !res) {
            Log::rtp()->warn("media bridge: failed to close leg_a: {}", res.error().message());
        }
        if (auto res = self->impl_->session_b_.close(); !res) {
            Log::rtp()->warn("media bridge: failed to close leg_b: {}", res.error().message());
        }
    });
}

} // namespace SbcEngine
