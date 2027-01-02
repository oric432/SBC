#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/write.hpp>
#include <glaze/net/http_server.hpp>
#include <glaze/net/websocket_connection.hpp>

#include "control_plane/ws_connection.hpp"
#include "control_plane/control_plane_client.hpp"
#include "metrics/metrics.hpp"

namespace SbcEngine {

namespace {
namespace Asio = boost::asio;

constexpr std::chrono::seconds kConnectTimeout{2};

// A loopback port nothing is listening on: bound to learn a free number, then
// closed again.
std::string unused_port() {
    Asio::io_context ioc;
    const Asio::ip::tcp::acceptor acceptor{ioc, Asio::ip::tcp::endpoint{Asio::ip::make_address("127.0.0.1"), 0}};
    return std::to_string(acceptor.local_endpoint().port());
}

struct Recorder {
    int failures_ = 0;
    WsStage stage_ = WsStage::kSession;
    boost::system::error_code error_;
    int opens_ = 0;
    std::vector<std::string> messages_;
    std::function<void()> open_action_;
    std::function<void()> failure_action_;

    WsHandlers handlers() {
        return WsHandlers{
            .on_open =
                [this] {
                    ++opens_;
                    if (open_action_) open_action_();
                },
            .on_message = [this](const std::string& message) { messages_.push_back(message); },
            .on_failure =
                [this](WsStage failed_stage, boost::system::error_code err) {
                    ++failures_;
                    stage_ = failed_stage;
                    error_ = err;
                    if (failure_action_) failure_action_();
                }};
    }
};

struct StatusServer {
    int port_ = std::stoi(unused_port());
    std::atomic<int> connections_{0};
    std::mutex mutex_;
    std::vector<std::string> messages_;
    std::function<void(std::shared_ptr<glz::websocket_connection_interface>, std::string_view)> receive_;
    std::atomic<bool> ready_{false};
    std::jthread thread_;

    explicit StatusServer(decltype(receive_) receive = {})
        : receive_(std::move(receive)) {
        thread_ = std::jthread([this](const std::stop_token& stop) {
            glz::http_server server;
            const auto websocket = std::make_shared<glz::websocket_server>();
            websocket->on_open([this](const auto& connection, const glz::request&) {
                ++connections_;
                connection->send_text(R"({"type":"snapshot","seq":1})");
            });
            websocket->on_message([this](const auto& connection, std::string_view payload, glz::ws_opcode opcode) {
                if (opcode != glz::ws_opcode::text) {
                    return;
                }
                {
                    const std::scoped_lock lock(mutex_);
                    messages_.emplace_back(payload);
                }
                if (receive_) {
                    receive_(connection, payload);
                }
            });
            server.websocket("/", websocket);
            server.bind(static_cast<std::uint16_t>(port_));
            server.start();
            ready_ = true;
            while (!stop.stop_requested()) {
                std::this_thread::yield();
            }
            server.stop();
        });
        while (!ready_) {
            std::this_thread::yield();
        }
    }

    std::vector<std::string> messages() {
        const std::scoped_lock lock(mutex_);
        return messages_;
    }

    [[nodiscard]] ControlPlaneClientConfig config() const {
        constexpr std::chrono::seconds kRetryInterval{6};
        constexpr std::chrono::seconds kAckTimeout{8};
        return {
            .endpoint_ = {.host_ = "127.0.0.1", .port_ = std::to_string(port_), .target_ = "/"},
            .connect_timeout_ = kConnectTimeout,
            .retry_interval_ = kRetryInterval,
            .ack_timeout_ = kAckTimeout,
        };
    }
};

auto fragment_header(glz::ws_opcode opcode, bool final, std::uint64_t length) {
    glz::ws_frame_header frame;
    frame.opcode(opcode);
    frame.fin(final);
    constexpr std::uint8_t kExtendedLengthMarker = 127;
    constexpr unsigned kBitsPerByte = 8;
    frame.payload_len(kExtendedLengthMarker);

    std::array<std::uint8_t, sizeof(frame.data) + sizeof(length)> header{};
    header.at(0) = frame.data[0];
    header.at(1) = frame.data[1];
    for (auto& byte : std::span{header}.subspan(sizeof(frame.data)) | std::views::reverse) {
        byte = static_cast<std::uint8_t>(length);
        length >>= kBitsPerByte;
    }
    return header;
}

void check_snapshot_limit(
    const std::vector<std::string>& messages,
    const std::string& snapshot,
    std::span<const std::uint8_t> close_frame) {
    REQUIRE(messages.size() == 1);
    const bool snapshot_matches = messages.front() == snapshot;
    CHECK(snapshot_matches);
    REQUIRE(parse_incoming_message(messages.front()).has_value());
    glz::ws_frame_header close_header;
    close_header.data[0] = close_frame.at(0);
    close_header.data[1] = close_frame.at(1);
    CHECK(close_header.opcode() == glz::ws_opcode::close);
    REQUIRE(close_header.mask());
    constexpr unsigned kBitsPerByte = 8;
    const auto close_code_high = static_cast<unsigned>(close_frame.at(6)) ^ static_cast<unsigned>(close_frame.at(2));
    const auto close_code_low = static_cast<unsigned>(close_frame.at(7)) ^ static_cast<unsigned>(close_frame.at(3));
    CHECK(
        ((close_code_high << kBitsPerByte) | close_code_low) ==
        static_cast<unsigned>(glz::ws_close_code::message_too_big));
}
} // namespace

TEST_CASE("WsConnection limits the whole fragmented snapshot", "[ws_connection]") {
    constexpr std::size_t kMessageLimit = 8UZ * 1024 * 1024;
    constexpr std::string_view kSnapshotPrefix =
        R"({"type":"snapshot","routes_snapshot":{"schema_version":2,"table_id":"test","version":1,"routes":[]},"users_snapshot":{"users":[{"username":")";
    constexpr std::string_view kSnapshotSuffix =
        R"(","realm":"example.com","ha1":"0123456789abcdef0123456789abcdef","enabled":true}]}})";
    std::string snapshot{kSnapshotPrefix};
    snapshot.append(kMessageLimit - kSnapshotPrefix.size() - kSnapshotSuffix.size(), 'a');
    snapshot.append(kSnapshotSuffix);

    const auto first = std::string_view{snapshot}.substr(0, kMessageLimit / 2);
    const auto last = std::string_view{snapshot}.substr(first.size());
    const auto first_header = fragment_header(glz::ws_opcode::text, false, first.size());
    const auto last_header = fragment_header(glz::ws_opcode::continuation, true, last.size());
    constexpr std::string_view kExtraByte = " ";
    const auto oversized_header = fragment_header(glz::ws_opcode::continuation, true, last.size() + kExtraByte.size());
    std::string request;
    std::string response;
    constexpr std::size_t kMaskedClosePrefixBytes = 8;
    std::array<std::uint8_t, kMaskedClosePrefixBytes> close_frame{};

    Asio::io_context ioc;
    Asio::ip::tcp::acceptor acceptor{ioc, {Asio::ip::make_address("127.0.0.1"), 0}};
    Recorder recorder;
    const auto connection = std::make_shared<WsConnection>(
        ioc.get_executor(),
        WsUrlParts{.host_ = "127.0.0.1", .port_ = std::to_string(acceptor.local_endpoint().port()), .target_ = "/"},
        kConnectTimeout,
        recorder.handlers());

    Asio::ip::tcp::socket socket{ioc};
    boost::system::error_code server_error;
    const auto record_error = [&](boost::system::error_code error) {
        if (error) {
            server_error = error;
            ioc.stop();
        }
        return static_cast<bool>(error);
    };
    const auto on_close_read = [&](boost::system::error_code error, std::size_t) {
        server_error = error;
        ioc.stop();
    };
    const auto on_fragments_written = [&](boost::system::error_code error, std::size_t) {
        if (record_error(error)) {
            return;
        }
        Asio::async_read(socket, Asio::buffer(close_frame), on_close_read);
    };
    const auto on_upgrade_read = [&](boost::system::error_code error, std::size_t) {
        if (record_error(error)) {
            return;
        }
        constexpr std::string_view kKeyHeader = "Sec-WebSocket-Key: ";
        const auto key_header_start = request.find(kKeyHeader);
        if (key_header_start == std::string::npos) {
            record_error(Asio::error::invalid_argument);
            return;
        }
        const auto key_start = key_header_start + kKeyHeader.size();
        const auto key = std::string_view{request}.substr(key_start, request.find("\r\n", key_start) - key_start);
        response = std::format(
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Accept: {}\r\n\r\n",
            glz::ws_util::generate_accept_key(key));
        const std::array buffers{
            Asio::const_buffer{Asio::buffer(response)},
            Asio::const_buffer{Asio::buffer(first_header)},
            Asio::buffer(first),
            Asio::const_buffer{Asio::buffer(last_header)},
            Asio::buffer(last),
            Asio::const_buffer{Asio::buffer(first_header)},
            Asio::buffer(first),
            Asio::const_buffer{Asio::buffer(oversized_header)},
            Asio::buffer(kExtraByte),
            Asio::buffer(last),
        };
        Asio::async_write(socket, buffers, on_fragments_written);
    };
    acceptor.async_accept(socket, [&](boost::system::error_code error) {
        if (record_error(error)) {
            return;
        }
        Asio::async_read_until(socket, Asio::dynamic_buffer(request), "\r\n\r\n", on_upgrade_read);
    });
    connection->start();
    constexpr std::chrono::seconds kTestTimeout{5};
    ioc.run_for(kTestTimeout);
    REQUIRE_FALSE(server_error);

    check_snapshot_limit(recorder.messages_, snapshot, close_frame);
}

TEST_CASE("WsConnection opens, exchanges messages, and reports server close", "[ws_connection]") {
    const auto port = std::stoi(unused_port());
    std::atomic<bool> server_ready = false;
    std::atomic<bool> stop_server = false;
    std::thread server_thread([&] {
        glz::http_server server;
        auto websocket = std::make_shared<glz::websocket_server>();
        websocket->on_open(
            [](auto connection, const glz::request&) { connection->send_text(R"({"type":"snapshot"})"); });
        websocket->on_message([](auto connection, std::string_view, glz::ws_opcode opcode) {
            if (opcode == glz::ws_opcode::text) {
                connection->send_text(R"({"type":"ack","success":true})");
                connection->close();
            }
        });
        server.websocket("/", websocket);
        server.bind(static_cast<std::uint16_t>(port));
        server.start();
        server_ready = true;
        while (!stop_server) {
            std::this_thread::yield();
        }
        server.stop();
    });
    while (!server_ready) {
        std::this_thread::yield();
    }

    Asio::io_context ioc;
    Recorder recorder;
    auto connection = std::make_shared<WsConnection>(
        ioc.get_executor(),
        WsUrlParts{.host_ = "127.0.0.1", .port_ = std::to_string(port), .target_ = "/"},
        kConnectTimeout,
        recorder.handlers());
    recorder.open_action_ = [connection] { connection->write("client"); };
    recorder.failure_action_ = [&ioc] { ioc.stop(); };
    connection->start();
    ioc.run();
    connection.reset();
    ioc.restart();
    ioc.run();
    stop_server = true;
    server_thread.join();

    CHECK(recorder.opens_ == 1);
    CHECK(recorder.messages_ == std::vector<std::string>{R"({"type":"snapshot"})", R"({"type":"ack","success":true})"});
    CHECK(recorder.failures_ == 1);
    CHECK(recorder.stage_ == WsStage::kSession);
    CHECK(recorder.error_ == Asio::error::connection_reset);
}

TEST_CASE("WsConnection forwards a failed acknowledgement", "[ws_connection]") {
    const auto port = std::stoi(unused_port());
    std::atomic<bool> server_ready = false;
    std::atomic<bool> stop_server = false;
    std::thread server_thread([&] {
        glz::http_server server;
        auto websocket = std::make_shared<glz::websocket_server>();
        websocket->on_message([](auto connection, std::string_view, glz::ws_opcode opcode) {
            if (opcode == glz::ws_opcode::text) {
                connection->send_text(R"({"type":"ack","success":false})");
                connection->close();
            }
        });
        server.websocket("/", websocket);
        server.bind(static_cast<std::uint16_t>(port));
        server.start();
        server_ready = true;
        while (!stop_server) {
            std::this_thread::yield();
        }
        server.stop();
    });
    while (!server_ready) {
        std::this_thread::yield();
    }

    Asio::io_context ioc;
    Recorder recorder;
    auto connection = std::make_shared<WsConnection>(
        ioc.get_executor(),
        WsUrlParts{.host_ = "127.0.0.1", .port_ = std::to_string(port), .target_ = "/"},
        kConnectTimeout,
        recorder.handlers());
    recorder.open_action_ = [connection] { connection->write("client"); };
    recorder.failure_action_ = [&ioc] { ioc.stop(); };
    connection->start();
    ioc.run();
    connection.reset();
    ioc.restart();
    ioc.run();
    stop_server = true;
    server_thread.join();

    CHECK(recorder.messages_ == std::vector<std::string>{R"({"type":"ack","success":false})"});
}

TEST_CASE("ControlPlaneClient refreshes SIP targets from pushed snapshots", "[control_plane_client]") {
    const auto port = std::stoi(unused_port());
    std::atomic<bool> server_ready = false;
    std::atomic<bool> stop_server = false;
    std::thread server_thread([&] {
        glz::http_server server;
        const auto websocket = std::make_shared<glz::websocket_server>();
        websocket->on_open([](const auto& connection, const glz::request&) {
            connection->send_text(
                R"({"type":"snapshot","seq":1,"routes_snapshot":{"schema_version":2,"table_id":"test","version":1,"routes":[{"id":"first","match":{"dest_pattern":"_.","source_cidr":[]},"action":"route","priority":1,"targets":[{"kind":"sip","address":"192.0.2.1","port":5060},{"kind":"registered","address":"alice","port":0}],"rewrite":{}}]}})");
        });
        websocket->on_message([](const auto& connection, std::string_view message, glz::ws_opcode opcode) {
            if (opcode == glz::ws_opcode::text && message.find("\"call_started\"") != std::string_view::npos) {
                connection->send_text(
                    R"({"type":"snapshot","seq":2,"routes_snapshot":{"schema_version":2,"table_id":"test","version":2,"routes":[{"id":"replacement","match":{"dest_pattern":"_.","source_cidr":[]},"action":"route","priority":1,"targets":[{"kind":"sip","address":"192.0.2.2","port":5070}],"rewrite":{}}]}})");
                connection->send_text(R"({"type":"ack","success":true})");
            }
        });
        server.websocket("/", websocket);
        server.bind(static_cast<std::uint16_t>(port));
        server.start();
        server_ready = true;
        while (!stop_server) {
            std::this_thread::yield();
        }
        server.stop();
    });
    while (!server_ready) {
        std::this_thread::yield();
    }

    Asio::io_context ioc;
    RoutesStore routes_store;
    UsersStore users_store;
    Metrics metrics("test", "boot", std::chrono::steady_clock::now());
    const auto client = std::make_shared<ControlPlaneClient>(
        ioc.get_executor(),
        ControlPlaneClientConfig{
            .endpoint_ = {.host_ = "127.0.0.1", .port_ = std::to_string(port), .target_ = "/"},
            .connect_timeout_ = kConnectTimeout,
            .retry_interval_ = std::chrono::seconds{1},
        },
        &routes_store,
        &users_store,
        metrics);
    client->start();
    ioc.run_for(kConnectTimeout);
    const auto initial = routes_store.sip_targets_snapshot(0).value_or(SipTargetsSnapshot{});

    client->send_call_started(Protocols::CallStarted{});
    ioc.restart();
    ioc.run_for(kConnectTimeout);
    const auto replacement = routes_store.sip_targets_snapshot(initial.generation_).value_or(SipTargetsSnapshot{});

    client->stop();
    ioc.restart();
    ioc.run();
    stop_server = true;
    server_thread.join();

    constexpr int kInitialPort = 5060;
    constexpr int kReplacementPort = 5070;
    CHECK(replacement.generation_ > initial.generation_);
    CHECK(
        *initial.targets_ == std::unordered_map<SipTarget, std::uint64_t, SipTargetHash>{
                                 {{.address_ = "192.0.2.1", .port_ = kInitialPort}, initial.generation_}});
    CHECK(
        *replacement.targets_ == std::unordered_map<SipTarget, std::uint64_t, SipTargetHash>{
                                     {{.address_ = "192.0.2.2", .port_ = kReplacementPort}, replacement.generation_}});
}

TEST_CASE("ControlPlaneClient reconnects when an acknowledgement times out", "[control_plane_client]") {
    const auto port = std::stoi(unused_port());
    std::atomic<bool> server_ready = false;
    std::atomic<bool> stop_server = false;
    std::atomic<int> connections = 0;
    std::thread server_thread([&] {
        glz::http_server server;
        auto websocket = std::make_shared<glz::websocket_server>();
        websocket->on_open([&connections](auto connection, const glz::request&) {
            ++connections;
            connection->send_text(R"({"type":"snapshot","seq":1})");
        });
        server.websocket("/", websocket);
        server.bind(static_cast<std::uint16_t>(port));
        server.start();
        server_ready = true;
        while (!stop_server) {
            std::this_thread::yield();
        }
        server.stop();
    });
    while (!server_ready) {
        std::this_thread::yield();
    }

    Asio::io_context ioc;
    RoutesStore routes_store;
    UsersStore users_store;
    Metrics metrics("test", "boot", std::chrono::steady_clock::now());
    auto client = std::make_shared<ControlPlaneClient>(
        ioc.get_executor(),
        ControlPlaneClientConfig{
            .endpoint_ = {.host_ = "127.0.0.1", .port_ = std::to_string(port), .target_ = "/"},
            .connect_timeout_ = kConnectTimeout,
            .retry_interval_ = std::chrono::seconds{0},
            .ack_timeout_ = std::chrono::milliseconds{100}},
        &routes_store,
        &users_store,
        metrics);
    client->start();
    client->send_call_started(Protocols::CallStarted{});
    client->send_call_updated(Protocols::CallUpdated{});
    Asio::steady_timer stop_timer{ioc, std::chrono::seconds{1}};
    stop_timer.async_wait([&](boost::system::error_code) {
        client->stop();
        ioc.stop();
    });
    ioc.run();
    stop_server = true;
    server_thread.join();

    CHECK(connections >= 2);
}

TEST_CASE("WsConnection reports a handshake timeout", "[ws_connection]") {
    Asio::io_context ioc;
    Asio::ip::tcp::acceptor acceptor{ioc, {Asio::ip::make_address("127.0.0.1"), 0}};
    auto socket = std::make_shared<Asio::ip::tcp::socket>(ioc);
    acceptor.async_accept(*socket, [](boost::system::error_code) {});
    Recorder recorder;
    auto connection = std::make_shared<WsConnection>(
        ioc.get_executor(),
        WsUrlParts{.host_ = "127.0.0.1", .port_ = std::to_string(acceptor.local_endpoint().port()), .target_ = "/"},
        std::chrono::seconds{1},
        recorder.handlers());
    recorder.failure_action_ = [&ioc] { ioc.stop(); };
    connection->start();
    ioc.run();
    acceptor.close();
    socket->close();
    connection.reset();
    ioc.restart();
    ioc.run();

    CHECK(recorder.failures_ == 1);
    CHECK(recorder.stage_ == WsStage::kConnect);
    CHECK(recorder.error_ == Asio::error::timed_out);
    CHECK(recorder.opens_ == 0);
}

TEST_CASE("WsConnection converts standard errors to Boost errors", "[ws_connection]") {
    const auto generic = to_boost_error(std::make_error_code(std::errc::timed_out));
    CHECK(generic.value() == static_cast<int>(std::errc::timed_out));
    CHECK(generic.category() == boost::system::generic_category());

    const auto system = to_boost_error(std::error_code{42, std::system_category()});
    CHECK(system.value() == 42);
    CHECK(system.category() == boost::system::system_category());
}

TEST_CASE("WsConnection reports a refused connect once, as a connect-stage failure", "[ws_connection]") {
    Asio::io_context ioc;
    Recorder recorder;
    auto connection = std::make_shared<WsConnection>(
        ioc.get_executor(),
        WsUrlParts{.host_ = "127.0.0.1", .port_ = unused_port(), .target_ = "/"},
        kConnectTimeout,
        recorder.handlers());

    connection->start();
    ioc.run();

    CHECK(recorder.failures_ == 1);
    CHECK(recorder.stage_ == WsStage::kConnect);
    CHECK(recorder.error_ == Asio::error::connection_refused);
    CHECK(recorder.opens_ == 0);
    CHECK_FALSE(connection->is_open());
}

TEST_CASE("WsConnection fires no handler after cancel", "[ws_connection]") {
    Asio::io_context ioc;
    Recorder recorder;
    auto connection = std::make_shared<WsConnection>(
        ioc.get_executor(),
        WsUrlParts{.host_ = "127.0.0.1", .port_ = unused_port(), .target_ = "/"},
        kConnectTimeout,
        recorder.handlers());

    connection->start();
    connection->cancel();
    ioc.run();

    CHECK(recorder.failures_ == 0);
    CHECK(recorder.opens_ == 0);
}

TEST_CASE("WsConnection emits no callback for a disconnected write", "[ws_connection]") {
    Asio::io_context ioc;
    Recorder recorder;
    auto connection = std::make_shared<WsConnection>(
        ioc.get_executor(),
        WsUrlParts{.host_ = "127.0.0.1", .port_ = unused_port(), .target_ = "/"},
        kConnectTimeout,
        recorder.handlers());

    connection->write("payload");

    CHECK(recorder.messages_.empty());
    CHECK(recorder.failures_ == 0);
}

TEST_CASE("WsStage has a readable name", "[ws_connection]") {
    CHECK(to_string(WsStage::kConnect) == "connect");
    CHECK(to_string(WsStage::kSession) == "session");
}

TEST_CASE("WsConnection coalesces pending status before sending through Glaze", "[ws_connection][status]") {
    StatusServer server;
    Asio::io_context ioc;
    Recorder recorder;
    const auto connection = std::make_shared<WsConnection>(
        ioc.get_executor(),
        server.config().endpoint_,
        kConnectTimeout,
        recorder.handlers());
    recorder.open_action_ = [&] {
        connection->write("event-one");
        constexpr int kStatusBurst{1000};
        for (int index = 0; index < kStatusBurst; ++index) {
            connection->write_status(std::to_string(index));
        }
        connection->write("event-two");
    };
    connection->start();
    constexpr std::chrono::milliseconds kInitialWait{300};
    ioc.run_for(kInitialWait);
    connection->cancel();
    ioc.restart();
    ioc.run();
    CHECK(server.messages() == std::vector<std::string>{"event-one", "999", "event-two"});
    CHECK(recorder.failures_ == 0);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) - Catch assertions expand into branches
TEST_CASE(
    "ControlPlaneClient sends immediate and periodic status while a call awaits ACK",
    "[control_plane_client][status]") {
    std::atomic<int> statuses{0};
    StatusServer server([&](const auto& connection, std::string_view payload) {
        const auto envelope = parse_envelope(payload);
        if (!envelope) {
            return;
        }
        if (envelope->engine_status) {
            // Release the outstanding call ACK only after observing a periodic status.
            if (++statuses == 2) {
                connection->send_text(R"({"type":"ack","success":true})");
            }
        }
        else if (envelope->type == Protocols::WsMessageType::kCallTerminated) {
            connection->send_text(R"({"type":"ack","success":true})");
        }
    });
    Asio::io_context ioc;
    RoutesStore routes;
    UsersStore users;
    int snapshots = 0;
    const auto startup = std::chrono::steady_clock::time_point{};
    Metrics metrics("engine", "boot", startup, [&] { return startup + std::chrono::seconds{snapshots++}; });
    auto client = std::make_shared<ControlPlaneClient>(ioc.get_executor(), server.config(), &routes, &users, metrics);
    client->start();
    client->send_call_started({});
    client->send_call_terminated({});
    constexpr std::chrono::milliseconds kInitialWait{300};
    ioc.run_for(kInitialWait);
    auto messages = server.messages();
    REQUIRE(messages.size() == 2);
    REQUIRE(parse_envelope(messages.front()));
    CHECK(parse_envelope(messages.front())->engine_status.has_value());
    CHECK(parse_envelope(messages.back())->type == Protocols::WsMessageType::kCallStarted);
    metrics.set_ready(true);
    metrics.calls().session_created();
    metrics.registrations().publish_registered_users(3);
    constexpr int kRouteVersion = 42;
    metrics.routing().publish_applied_version(kRouteVersion);
    ioc.restart();
    constexpr std::chrono::seconds kStatusInterval{5};
    ioc.run_for(kStatusInterval);
    messages = server.messages();
    REQUIRE(messages.size() == 4);
    const auto periodic = parse_envelope(messages.at(2));
    REQUIRE(periodic);
    REQUIRE(periodic->engine_status);
    if (periodic->engine_status) {
        CHECK(periodic->engine_status->uptime_seconds == 1);
        CHECK(periodic->engine_status->state == Protocols::EngineState::Ready);
        CHECK(periodic->engine_status->route_snapshot_version == kRouteVersion);
        REQUIRE(periodic->engine_status->metrics);
        if (periodic->engine_status->metrics) {
            const auto& business = *periodic->engine_status->metrics;
            CHECK(business.calls_active == 1);
            CHECK(business.calls_peak == 1);
            CHECK(business.calls_total == 1);
            CHECK(business.registered_users == 3);
        }
    }
    CHECK(parse_envelope(messages.at(3))->type == Protocols::WsMessageType::kCallTerminated);
    CHECK(server.connections_ == 1);
    client->stop();
    ioc.restart();
    ioc.run();
    const std::weak_ptr weak = client;
    client.reset();
    CHECK(weak.expired());
    CHECK(snapshots == 2);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) - Catch assertions expand into branches
TEST_CASE(
    "ControlPlaneClient cancels disconnected status timers and snapshots afresh on reconnect",
    "[control_plane_client][status]") {
    std::atomic<int> received{0};
    StatusServer server([&](const auto& connection, std::string_view payload) {
        const auto envelope = parse_envelope(payload);
        if (envelope && envelope->engine_status && ++received == 1) {
            connection->close();
        }
    });
    Asio::io_context ioc;
    RoutesStore routes;
    UsersStore users;
    int snapshots = 0;
    const auto startup = std::chrono::steady_clock::time_point{};
    Metrics metrics("engine", "same-boot", startup, [&] { return startup + std::chrono::seconds{snapshots++}; });
    const auto client =
        std::make_shared<ControlPlaneClient>(ioc.get_executor(), server.config(), &routes, &users, metrics);
    client->start();
    constexpr std::chrono::milliseconds kDisconnectedWait{5500};
    ioc.run_for(kDisconnectedWait);
    CHECK(snapshots == 1);
    CHECK(server.connections_ == 1);
    ioc.restart();
    constexpr std::uint64_t kRegisteredUsers = 7;
    metrics.registrations().publish_registered_users(kRegisteredUsers);
    constexpr std::chrono::seconds kReconnectWait{1};
    ioc.run_for(kReconnectWait);
    CHECK(server.connections_ == 2);
    const auto messages = server.messages();
    REQUIRE(messages.size() == 2);
    const auto fresh = parse_envelope(messages.back());
    REQUIRE(fresh);
    REQUIRE(fresh->engine_status);
    if (fresh->engine_status) {
        CHECK(fresh->engine_status->boot_id == "same-boot");
        CHECK(fresh->engine_status->uptime_seconds == 1);
        REQUIRE(fresh->engine_status->metrics);
        if (fresh->engine_status->metrics) {
            CHECK(fresh->engine_status->metrics->registered_users == kRegisteredUsers);
        }
    }
    client->stop();
    ioc.restart();
    ioc.run();
    CHECK(snapshots == 2);
}

TEST_CASE("WsConnection discards pending status on cancellation", "[ws_connection][status]") {
    StatusServer server;
    Asio::io_context ioc;
    Recorder recorder;
    const auto connection = std::make_shared<WsConnection>(
        ioc.get_executor(),
        server.config().endpoint_,
        kConnectTimeout,
        recorder.handlers());
    recorder.open_action_ = [&] {
        connection->write("active");
        connection->write_status("discarded");
        connection->cancel();
        connection->write_status("after-cancel");
    };
    connection->start();
    ioc.run();
    const auto messages = server.messages();
    CHECK(std::ranges::none_of(messages, [](const auto& message) {
        return message == "discarded" || message == "after-cancel";
    }));
    CHECK(recorder.failures_ == 0);
    CHECK_FALSE(connection->is_open());
}

TEST_CASE("ControlPlaneClient publishes only successfully applied route versions", "[control_plane_client][status]") {
    const auto startup = std::chrono::steady_clock::time_point{};
    Metrics metrics("engine-test", "boot-test", startup, [startup] { return startup; });
    RoutesStore routes;
    UsersStore users;
    StatusServer server([](const auto& connection, std::string_view) {
        connection->send_text(
            R"({"type":"snapshot","seq":2,"routes_snapshot":{"schema_version":3,"table_id":"test","version":9,"routes":[]}})");
        connection->send_text(
            R"({"type":"snapshot","seq":3,"routes_snapshot":{"schema_version":2,"table_id":"test","version":0,"routes":[]}})");
        connection->send_text(
            R"({"type":"snapshot","seq":4,"routes_snapshot":{"schema_version":3,"table_id":"test","version":10,"routes":[]}})");
        connection->send_text(
            R"({"type":"snapshot","seq":3,"routes_snapshot":{"schema_version":2,"table_id":"test","version":11,"routes":[]}})");
    });
    Asio::io_context ioc;
    const auto client =
        std::make_shared<ControlPlaneClient>(ioc.get_executor(), server.config(), &routes, &users, metrics);
    CHECK_FALSE(metrics.snapshot().route_snapshot_version.has_value());
    client->start();
    constexpr std::chrono::milliseconds kSnapshotWait{300};
    ioc.run_for(kSnapshotWait);
    client->stop();
    ioc.restart();
    ioc.run();
    CHECK(metrics.snapshot().route_snapshot_version == 0);
    CHECK(routes.version() == 0);
    const auto messages = server.messages();
    REQUIRE(messages.size() == 1);
    const auto initial = parse_envelope(messages.front());
    REQUIRE(initial);
    REQUIRE(initial->engine_status);
    if (initial->engine_status) {
        CHECK_FALSE(initial->engine_status->route_snapshot_version.has_value());
    }
}

} // namespace SbcEngine
