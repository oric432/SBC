#include "registrar_actions.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "net/rtp/rtp_inactivity_timer.hpp"
#include "core/utils/log.hpp"

namespace SbcEngine {

namespace {

std::string to_std_string(const pj_str_t& str) {
    return {str.ptr, static_cast<std::size_t>(str.slen)};
}

pjsip_uri* parse_uri(pj_pool_t* pool, const std::string& uri_str) {
    // pjsip_parse_uri may modify the buffer in place, so it needs its own
    // pool-allocated, mutable copy rather than uri_str's own storage.
    auto* buf = static_cast<char*>(pj_pool_alloc(pool, uri_str.size() + 1));
    std::memcpy(buf, uri_str.data(), uri_str.size());
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic) — PJSIP C API
    buf[uri_str.size()] = '\0';
    return pjsip_parse_uri(pool, buf, uri_str.size(), 0);
}

std::string print_contact_uri(pj_pool_t* /*pool*/, pjsip_uri* uri) {
    std::array<char, PJSIP_MAX_URL_SIZE> buf{};
    const int len = pjsip_uri_print(PJSIP_URI_IN_CONTACT_HDR, uri, buf.data(), buf.size());
    if (len < 0) {
        return {};
    }
    return {buf.data(), static_cast<std::size_t>(len)};
}

int raw_expires_for_contact(
    const pjsip_contact_hdr* contact,
    std::optional<int> top_level_expires,
    int default_expires) {
    if (contact->expires != PJSIP_EXPIRES_NOT_SPECIFIED) {
        return static_cast<int>(contact->expires);
    }
    if (top_level_expires) {
        return *top_level_expires;
    }
    return default_expires;
}

// PJSIP has no typed header for User-Agent (sip_msg.h lists it as
// PJSIP_H_USER_AGENT_UNIMP, "use pjsip_generic_string_hdr" instead), so it
// has to be looked up by name.
std::optional<std::string> extract_user_agent(const pjsip_msg* msg) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) — PJSIP C API (pj_str never mutates the buffer)
    const pj_str_t name = pj_str(const_cast<char*>("User-Agent"));
    const auto* hdr = static_cast<const pjsip_generic_string_hdr*>(pjsip_msg_find_hdr_by_name(msg, &name, nullptr));
    if (hdr == nullptr) {
        return std::nullopt;
    }
    return to_std_string(hdr->hvalue);
}

} // namespace

RegistrarActions::RegistrarActions(
    PjContext* ctx,
    UsersStore* users_store,
    BindingStore* binding_store,
    RegistrarConfig* config,
    RegistrationMetrics& metrics)
    : ctx_(ctx)
    , authenticator_(ctx, users_store)
    , binding_store_(binding_store)
    , config_(config)
    , metrics_(metrics) {}

void RegistrarActions::handle(pjsip_rx_data* rdata) {
    if (const auto aor = authenticator_.authenticate(rdata)) {
        process_registration(rdata, *aor);
    }
}

void RegistrarActions::process_registration(pjsip_rx_data* rdata, const std::string& aor) {
    const pjsip_msg* msg = rdata->msg_info.msg;
    const auto user_agent = extract_user_agent(msg);

    const auto* expires_hdr = static_cast<pjsip_expires_hdr*>(pjsip_msg_find_hdr(msg, PJSIP_H_EXPIRES, nullptr));
    const std::optional<int> top_level_expires =
        expires_hdr != nullptr ? std::optional<int>(static_cast<int>(expires_hdr->ivalue)) : std::nullopt;

    std::vector<pjsip_contact_hdr*> contacts;
    for (auto* hdr = static_cast<pjsip_contact_hdr*>(pjsip_msg_find_hdr(msg, PJSIP_H_CONTACT, nullptr)); hdr != nullptr;
         hdr = static_cast<pjsip_contact_hdr*>(pjsip_msg_find_hdr(msg, PJSIP_H_CONTACT, hdr->next))) {
        contacts.push_back(hdr);
    }

    if (contacts.empty()) {
        // Query: RFC 3261 10.3 -- REGISTER with no Contact just reports what's on file.
        send_ok(rdata, aor);
        return;
    }

    const bool has_star = std::ranges::any_of(contacts, [](const auto* contact) { return contact->star != 0; });
    if (has_star) {
        if (contacts.size() > 1) {
            respond(rdata, PJSIP_SC_BAD_REQUEST);
            return;
        }
        const int raw = raw_expires_for_contact(contacts.front(), top_level_expires, config_->max_expires_s_);
        if (raw != 0) {
            respond(rdata, PJSIP_SC_BAD_REQUEST);
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        for (const auto& binding : binding_store_->find_live(aor, now)) {
            mirror_registration(aor, binding, /*removed=*/true, user_agent);
        }
        binding_store_->remove_all(aor);
        publish_metrics(now);
        send_ok(rdata, aor);
        return;
    }

    // Reject a too-brief request before touching BindingStore at all.
    if (reject_if_too_brief(rdata, contacts, top_level_expires)) {
        return;
    }

    const std::string call_id = to_std_string(rdata->msg_info.cid->id);
    const int cseq = rdata->msg_info.cseq->cseq;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay,hicpp-no-array-decay) — PJSIP C API
    const std::string source_address(rdata->pkt_info.src_name);
    const int source_port = rdata->pkt_info.src_port;
    const auto now = std::chrono::steady_clock::now();

    std::vector<Binding> new_bindings;
    new_bindings.reserve(contacts.size());
    for (const auto* contact : contacts) {
        std::string contact_uri = print_contact_uri(rdata->tp_info.pool, contact->uri);
        // print_contact_uri() returns "" on a pjsip_uri_print() failure --
        // storing that would produce a Contact header with no URI in a later
        // 200 OK (parse_uri() returns nullptr for an empty string).
        if (contact_uri.empty()) {
            respond(rdata, PJSIP_SC_BAD_REQUEST);
            return;
        }
        const int raw = raw_expires_for_contact(contact, top_level_expires, config_->max_expires_s_);
        const int granted = raw == 0 ? 0 : std::min(raw, config_->max_expires_s_);
        new_bindings.push_back(
            Binding{
                .contact_uri_ = std::move(contact_uri),
                .source_address_ = source_address,
                .source_port_ = source_port,
                .transport_ = "udp",
                .call_id_ = call_id,
                .cseq_ = cseq,
                .expires_at_ = now + std::chrono::seconds(granted),
                .refreshed_at_ = now,
                .mirrored_at_ = {}});
    }

    const std::vector<bool> mirror_decisions = decide_mirrors(aor, new_bindings, now);

    if (binding_store_->apply_contacts(aor, new_bindings) == BindingStore::ApplyResult::kCallIdCseqConflict) {
        respond(rdata, PJSIP_SC_BAD_REQUEST);
        return;
    }

    publish_metrics(now);
    for (std::size_t i = 0; i < new_bindings.size(); ++i) {
        if (!mirror_decisions[i]) {
            continue;
        }
        const auto& binding = new_bindings[i];
        const bool removed = binding.expires_at_ <= binding.refreshed_at_;
        mirror_registration(aor, binding, removed, user_agent);
    }

    send_ok(rdata, aor);
}

std::vector<bool> RegistrarActions::decide_mirrors(
    const std::string& aor,
    std::vector<Binding>& new_bindings,
    std::chrono::steady_clock::time_point now) const {
    // Snapshot what was live before the caller's apply_contacts() call
    // overwrites it -- each decision below needs to compare an incoming
    // contact against its own prior state.
    std::unordered_map<std::string, Binding> previous_by_contact;
    for (auto& binding : binding_store_->find_live(aor, now)) {
        previous_by_contact.emplace(binding.contact_uri_, std::move(binding));
    }

    std::vector<bool> decisions;
    decisions.reserve(new_bindings.size());
    for (auto& binding : new_bindings) {
        const bool removed = binding.expires_at_ <= binding.refreshed_at_;
        const auto previous_iter = previous_by_contact.find(binding.contact_uri_);
        const std::optional<Binding> previous =
            previous_iter != previous_by_contact.end() ? std::optional<Binding>(previous_iter->second) : std::nullopt;
        const bool mirror = should_mirror(previous, binding, removed, now);
        // Skipped: carry the prior mirror timestamp forward rather than
        // losing it -- should_mirror() guarantees previous is set whenever
        // mirror is false (only removed/new bindings mirror unconditionally).
        binding.mirrored_at_ = mirror ? now : previous->mirrored_at_;
        decisions.push_back(mirror);
    }
    return decisions;
}

bool RegistrarActions::should_mirror(
    const std::optional<Binding>& previous,
    const Binding& incoming,
    bool removed,
    std::chrono::steady_clock::time_point now) {
    if (removed || !previous) {
        return true;
    }
    if (previous->source_address_ != incoming.source_address_ || previous->source_port_ != incoming.source_port_ ||
        previous->transport_ != incoming.transport_) {
        return true;
    }
    const auto granted_lifetime = incoming.expires_at_ - incoming.refreshed_at_;
    return now - previous->mirrored_at_ >= granted_lifetime / 2;
}

bool RegistrarActions::reject_if_too_brief(
    pjsip_rx_data* rdata,
    const std::vector<pjsip_contact_hdr*>& contacts,
    std::optional<int> top_level_expires) {
    for (const auto* contact : contacts) {
        const int raw = raw_expires_for_contact(contact, top_level_expires, config_->max_expires_s_);
        if (raw == 0 || raw >= config_->min_expires_s_) {
            continue;
        }
        pjsip_tx_data* tdata = nullptr;
        const pj_status_t create_status =
            pjsip_endpt_create_response(ctx_->endpt_, rdata, PJSIP_SC_INTERVAL_TOO_BRIEF, nullptr, &tdata);
        if (create_status != PJ_SUCCESS) {
            Log::sip()->error("reject_if_too_brief: pjsip_endpt_create_response failed ({})", create_status);
            return true;
        }
        auto* min_expires = pjsip_min_expires_hdr_create(tdata->pool, static_cast<unsigned>(config_->min_expires_s_));
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) — PJSIP C API
        pjsip_msg_add_hdr(tdata->msg, reinterpret_cast<pjsip_hdr*>(min_expires));
        pjsip_response_addr res_addr;
        const pj_status_t addr_status = pjsip_get_response_addr(tdata->pool, rdata, &res_addr);
        if (addr_status != PJ_SUCCESS) {
            Log::sip()->error("reject_if_too_brief: pjsip_get_response_addr failed ({})", addr_status);
            pjsip_tx_data_dec_ref(tdata);
            return true;
        }
        pjsip_endpt_send_response(ctx_->endpt_, &res_addr, tdata, nullptr, nullptr);
        return true;
    }
    return false;
}

void RegistrarActions::respond(pjsip_rx_data* rdata, int status_code) {
    if (ctx_ == nullptr || ctx_->endpt_ == nullptr) {
        Log::sip()->error("respond: no endpoint");
        return;
    }
    pjsip_tx_data* tdata = nullptr;
    const pj_status_t create_status = pjsip_endpt_create_response(ctx_->endpt_, rdata, status_code, nullptr, &tdata);
    if (create_status != PJ_SUCCESS) {
        Log::sip()->error("respond: pjsip_endpt_create_response failed ({})", create_status);
        return;
    }
    pjsip_response_addr res_addr;
    const pj_status_t addr_status = pjsip_get_response_addr(tdata->pool, rdata, &res_addr);
    if (addr_status != PJ_SUCCESS) {
        Log::sip()->error("respond: pjsip_get_response_addr failed ({})", addr_status);
        pjsip_tx_data_dec_ref(tdata);
        return;
    }
    pjsip_endpt_send_response(ctx_->endpt_, &res_addr, tdata, nullptr, nullptr);
}

void RegistrarActions::send_ok(pjsip_rx_data* rdata, const std::string& aor) {
    if (ctx_ == nullptr || ctx_->endpt_ == nullptr) {
        Log::sip()->error("send_ok: no endpoint");
        return;
    }
    pjsip_tx_data* tdata = nullptr;
    const pj_status_t create_status = pjsip_endpt_create_response(ctx_->endpt_, rdata, PJSIP_SC_OK, nullptr, &tdata);
    if (create_status != PJ_SUCCESS) {
        Log::sip()->error("send_ok: pjsip_endpt_create_response failed ({})", create_status);
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    for (const auto& binding : binding_store_->find_live(aor, now)) {
        auto* uri = parse_uri(tdata->pool, binding.contact_uri_);
        // Mirrors process_registration()'s write-time guard against
        // parse_uri() returning nullptr -- the stored contact_uri_ already
        // round-tripped through pjsip_uri_print() once, but re-parsing it
        // here is a second, independent chance to fail.
        if (uri == nullptr) {
            Log::sip()->error("send_ok: failed to re-parse stored contact URI, skipping ({})", binding.contact_uri_);
            continue;
        }
        auto* contact = pjsip_contact_hdr_create(tdata->pool);
        contact->uri = uri;
        contact->expires = static_cast<pj_uint32_t>(
            std::chrono::duration_cast<std::chrono::seconds>(binding.expires_at_ - now).count());
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) — PJSIP C API
        pjsip_msg_add_hdr(tdata->msg, reinterpret_cast<pjsip_hdr*>(contact));
    }

    pjsip_response_addr res_addr;
    const pj_status_t addr_status = pjsip_get_response_addr(tdata->pool, rdata, &res_addr);
    if (addr_status != PJ_SUCCESS) {
        Log::sip()->error("send_ok: pjsip_get_response_addr failed ({})", addr_status);
        pjsip_tx_data_dec_ref(tdata);
        return;
    }
    pjsip_endpt_send_response(ctx_->endpt_, &res_addr, tdata, nullptr, nullptr);
}

void RegistrarActions::mirror_registration(
    const std::string& aor,
    const Binding& binding,
    bool removed,
    const std::optional<std::string>& user_agent) {
    if (sink_ == nullptr) {
        return;
    }
    const auto expires_in_s = removed ? 0
                                      : static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(
                                                             binding.expires_at_ - std::chrono::steady_clock::now())
                                                             .count());
    sink_->send_registration(
        Protocols::RegistrationEvent{
            .aor = aor,
            .contact_uri = binding.contact_uri_,
            .source_address = binding.source_address_,
            .source_port = binding.source_port_,
            .transport = binding.transport_,
            .user_agent = user_agent,
            .expires_in_s = expires_in_s,
            .removed = removed});
}

void RegistrarActions::start_binding_sweep_timer(
    const boost::asio::any_io_executor& executor,
    std::chrono::steady_clock::duration interval) {
    binding_sweep_timer_ = std::make_shared<RtpInactivityTimer>(executor, interval);
    binding_sweep_timer_->start();
}

void RegistrarActions::stop_binding_sweep_timer() {
    if (binding_sweep_timer_) {
        binding_sweep_timer_->stop();
        binding_sweep_timer_.reset();
    }
}

void RegistrarActions::sweep_authentication(std::chrono::steady_clock::time_point now) {
    authenticator_.sweep(now);
}

void RegistrarActions::process_pending_binding_sweep() {
    if (!binding_sweep_timer_) {
        return;
    }
    binding_sweep_timer_->run_pending_scan([this]([[maybe_unused]] std::chrono::steady_clock::duration interval) {
        const auto now = std::chrono::steady_clock::now();
        binding_store_->sweep(now);
        publish_metrics(now);
    });
}

void RegistrarActions::refresh_metrics(std::chrono::steady_clock::time_point now) {
    if (next_metrics_refresh_ && now < *next_metrics_refresh_) {
        return;
    }
    publish_metrics(now);
    next_metrics_refresh_ = now + std::chrono::seconds{1};
}

void RegistrarActions::publish_metrics(std::chrono::steady_clock::time_point now) const {
    if (binding_store_ != nullptr) {
        metrics_.publish_registered_users(binding_store_->count_registered_users(now));
    }
}

} // namespace SbcEngine
