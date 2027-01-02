#ifndef SBC_ENGINE_TESTS_RECORDING_CALL_EVENT_SINK_HPP
#define SBC_ENGINE_TESTS_RECORDING_CALL_EVENT_SINK_HPP

#include <algorithm>
#include <utility>
#include <variant>
#include <vector>

#include "sip/call/i_call_event_sink.hpp"

namespace SbcEngine {

class RecordingCallEventSink final : public ICallEventSink {
public:
    void send_call_started(Protocols::CallStarted event) override { lifecycle_.emplace_back(std::move(event)); }
    void send_call_updated(Protocols::CallUpdated event) override { updates_.push_back(std::move(event)); }
    void send_call_terminated(Protocols::CallTerminated event) override { lifecycle_.emplace_back(std::move(event)); }

    [[nodiscard]] auto started_count() const {
        return std::ranges::count_if(lifecycle_, [](const auto& event) {
            return std::holds_alternative<Protocols::CallStarted>(event);
        });
    }

    std::vector<std::variant<Protocols::CallStarted, Protocols::CallTerminated>> lifecycle_;
    std::vector<Protocols::CallUpdated> updates_;
};

} // namespace SbcEngine

#endif
