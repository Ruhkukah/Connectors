#include "moex/connector_host/dtc_read_only_server.hpp"
#include "moex/plaza2/cgate/plaza2_private_state.hpp"
#include "moex/plaza2/cgate/plaza2_text.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <map>
#include <netinet/in.h>
#include <set>
#include <stdexcept>
#include <utility>
#include <sys/socket.h>
#include <unistd.h>

namespace moex::connector_host::dtc {
namespace {
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;
constexpr std::size_t kMaxLocalCredentialBytes = 256;

// Minimal wire subset of https://www.sierrachart.com/DTC_Files/DTCProtocol.proto
// (DTC v8). Fields 8-20 of message 145 are the pinned Kairos extension, not
// official DTC fields. No protobuf library or generated files are required.
void varint(Bytes& out, std::uint64_t n) {
    while (n >= 128) {
        out.push_back(static_cast<std::uint8_t>(n) | 128);
        n >>= 7;
    }
    out.push_back(static_cast<std::uint8_t>(n));
}
void integer(Bytes& out, unsigned field, std::uint64_t n) {
    varint(out, field * 8);
    varint(out, n);
}
void str(Bytes& out, unsigned field, const std::string& s) {
    if (!plaza2::cgate::text::valid_utf8(s))
        throw std::runtime_error("invalid UTF-8 output");
    varint(out, field * 8 + 2);
    varint(out, s.size());
    out.insert(out.end(), s.begin(), s.end());
}
void real(Bytes& out, unsigned field, float n) {
    varint(out, field * 8 + 5);
    auto bits = std::bit_cast<std::uint32_t>(n);
    for (unsigned i = 0; i < 4; ++i)
        out.push_back(static_cast<std::uint8_t>(bits >> (8 * i)));
}
void fixed64(Bytes& out, unsigned field, std::uint64_t bits) {
    varint(out, field * 8 + 1);
    for (unsigned i = 0; i < 8; ++i)
        out.push_back(static_cast<std::uint8_t>(bits >> (8 * i)));
}
void real64(Bytes& out, unsigned field, double n) {
    fixed64(out, field, std::bit_cast<std::uint64_t>(n));
}
Bytes frame(std::uint16_t type, const Bytes& payload) {
    const auto size = payload.size() + 4;
    if (size > UINT16_MAX)
        throw std::runtime_error("DTC output frame too large");
    Bytes out{static_cast<std::uint8_t>(size), static_cast<std::uint8_t>(size >> 8), static_cast<std::uint8_t>(type),
              static_cast<std::uint8_t>(type >> 8)};
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}
bool utf8(const std::string& s) {
    return plaza2::cgate::text::valid_utf8(s);
}
struct Field {
    unsigned wire{};
    std::uint64_t n{};
    std::string s;
};
struct Proto {
    std::map<unsigned, Field> fields;
    explicit Proto(const Bytes& b) {
        std::size_t pos = 0;
        auto read = [&]() {
            std::uint64_t n = 0;
            for (unsigned i = 0; i < 10; ++i) {
                if (pos == b.size())
                    throw std::runtime_error("truncated protobuf");
                const auto c = b[pos++];
                if (i == 9 && c > 1)
                    throw std::runtime_error("protobuf varint overflow");
                n |= std::uint64_t(c & 127) << (i * 7);
                if (!(c & 128))
                    return n;
            }
            throw std::runtime_error("protobuf varint overflow");
        };
        while (pos < b.size()) {
            auto tag = read();
            if ((tag >> 3) == 0 || (tag >> 3) > 536870911)
                throw std::runtime_error("invalid protobuf tag");
            Field f;
            f.wire = tag & 7;
            if (f.wire == 0)
                f.n = read();
            else if (f.wire == 2) {
                const auto len = read();
                if (len > b.size() - pos)
                    throw std::runtime_error("truncated protobuf string");
                f.s.assign(reinterpret_cast<const char*>(b.data() + pos), static_cast<std::size_t>(len));
                pos += static_cast<std::size_t>(len);
            } else if (f.wire == 1 || f.wire == 5) {
                auto len = f.wire == 1 ? 8U : 4U;
                if (len > b.size() - pos)
                    throw std::runtime_error("truncated protobuf fixed field");
                for (unsigned i = 0; i < len; ++i)
                    f.n |= std::uint64_t(b[pos++]) << (8 * i);
            } else
                throw std::runtime_error("unsupported protobuf wire type");
            fields[static_cast<unsigned>(tag >> 3)] = std::move(f);
        }
    }
    std::uint64_t number(unsigned key) const {
        auto it = fields.find(key);
        if (it == fields.end())
            return 0;
        if (it->second.wire != 0)
            throw std::runtime_error("wrong protobuf integer type");
        return it->second.n;
    }
    std::uint64_t fixed(unsigned key) const {
        auto it = fields.find(key);
        if (it == fields.end())
            return 0;
        if (it->second.wire != 1)
            throw std::runtime_error("wrong protobuf fixed64 type");
        return it->second.n;
    }
    double decimal(unsigned key) const {
        return std::bit_cast<double>(fixed(key));
    }
    std::string text(unsigned key) const {
        auto it = fields.find(key);
        if (it == fields.end())
            return {};
        if (it->second.wire != 2 || !utf8(it->second.s))
            throw std::runtime_error("invalid protobuf text");
        return it->second.s;
    }
};
std::optional<std::int32_t> trade_quantity(double n) {
    if (!std::isfinite(n) || n < 0 || n > INT32_MAX || std::trunc(n) != n)
        return std::nullopt;
    return static_cast<std::int32_t>(n);
}
bool trade_client_id(std::string_view id) {
    return !id.empty() && id.size() <= 64 &&
           id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
               std::string_view::npos;
}
std::optional<std::string> trade_price(double n, const std::string& exact) {
    if (!exact.empty()) {
        const auto value = plaza2::private_state::parse_session_decimal(exact);
        if (!value || value->units <= 0 ||
            (n != 0 && n != std::numeric_limits<double>::max() && static_cast<double>(value->units) / 100000.0 != n))
            return std::nullopt;
        return exact;
    }
    if (!std::isfinite(n) || n <= 0 || n >= 1e10)
        return std::nullopt;
    const auto units = std::llround(n * 100000.0);
    if (static_cast<double>(units) / 100000.0 != n)
        return std::nullopt;
    return std::to_string(units / 100000) + "." + std::to_string(100000 + units % 100000).substr(1);
}
unsigned order_status(OrderState state) {
    switch (state) {
    case OrderState::PendingNew:
        return 2;
    case OrderState::Working:
        return 4;
    case OrderState::PendingReplace:
        return 5;
    case OrderState::PendingCancel:
        return 6;
    case OrderState::Filled:
        return 7;
    case OrderState::Cancelled:
        return 8;
    case OrderState::Rejected:
        return 9;
    case OrderState::PartFilled:
        return 10;
    case OrderState::Unknown:
        return 0;
    }
    return 0;
}
unsigned witness_number(SessionReadyWitnessKind a) {
    using Kind = SessionReadyWitnessKind;
    switch (a) {
    case Kind::OnlineSynchronousEvent:
        return 1;
    case Kind::LateJoinCorroboratedSnapshot:
        return 3;
    default:
        return 0;
    }
}
bool nonblocking(int fd) {
    const auto flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
}
void close_fd(int& fd) {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}
bool bounded_constant_time_equal(std::string_view actual, std::string_view expected) noexcept {
    // The loop count is independent of both values and lengths.  Length is
    // folded into the result only after every bounded byte has been read.
    std::uint64_t different = actual.size() ^ expected.size();
    for (std::size_t i = 0; i < kMaxLocalCredentialBytes; ++i) {
        const auto actual_byte = i < actual.size() ? static_cast<std::uint8_t>(actual[i]) : 0;
        const auto expected_byte = i < expected.size() ? static_cast<std::uint8_t>(expected[i]) : 0;
        different |= actual_byte ^ expected_byte;
    }
    return different == 0 && actual.size() <= kMaxLocalCredentialBytes;
}
bool positive_float(std::string_view text, float& value) noexcept {
    if (text.empty() || text.size() > 64)
        return false;
    try {
        std::size_t end = 0;
        value = std::stof(std::string(text), &end);
        return end == text.size() && std::isfinite(value) && value > 0;
    } catch (...) {
        return false;
    }
}
bool exact_dtc_quantity(std::int64_t quantity, float& wire_quantity) noexcept {
    if (quantity <= 0)
        return false;
    wire_quantity = static_cast<float>(quantity);
    constexpr double int64_upper_exclusive = 9223372036854775808.0; // 2^63, exactly representable as double.
    if (!std::isfinite(wire_quantity) || wire_quantity <= 0 ||
        static_cast<double>(wire_quantity) >= int64_upper_exclusive)
        return false;
    return static_cast<std::int64_t>(wire_quantity) == quantity;
}
struct StatusSnapshot {
    DtcMarketDataSnapshot owned;
    const DtcMarketDataSnapshot* value;
    explicit StatusSnapshot(const DtcMarketDataSource& source) : value(source.status_snapshot_view()) {
        if (!value) {
            owned = source.status_snapshot();
            value = &owned;
        }
    }
    const DtcMarketDataSnapshot& get() const noexcept {
        return *value;
    }
};
} // namespace

struct DtcReadOnlyServer::Impl {
    DtcMarketDataSource& source;
    DtcReadOnlyServerConfig config;
    DtcFrameDecoder decoder;
    int listener{-1}, client{-1};
    std::uint16_t bound_port{};
    Bytes output;
    std::size_t sent{};
    bool negotiated{}, logged_on{}, closing{}, definition{}, depth_subscribed{}, trade_subscribed{};
    bool definitions_capability_advertised{};
    bool market_resync_pending{}, trades_resync_pending{}, market_unavailable_notified{}, crossed_wait{},
        crossed_snapshot_requested{};
    std::optional<std::uint64_t> orders_generation, positions_generation;
    std::set<std::string> delivered_fills;
    std::map<std::string, DtcOwnOrder> last_own_orders;
    std::optional<std::int64_t> last_own_position;
    std::optional<DtcOwnBalance> last_balance;
    std::array<std::optional<DtcTradeCommand>, 2> pending_trade_replies;
    std::uint32_t symbol_id{};
    std::uint32_t trade_symbol_id{};
    std::size_t depth_limit{};
    std::uint64_t batch{}, version{}, epoch{}, authority_epoch{}, commit_to_queue_ns{};
    std::uint64_t trade_stream_epoch{}, trade_cursor{}, trade_delivery_sequence{};
    std::vector<std::pair<std::size_t, std::size_t>> trade_output_ranges;
    std::string symbol, exchange, underlying_board, tick, error;
    std::int64_t isin{};
    unsigned witness{};
    std::optional<DtcSecurityDefinitionSnapshot> accepted_definition;
    std::uint64_t definition_stream_epoch{}, definition_authority_epoch{};
    unsigned definition_witness{};
    mutable DtcSecurityDefinitionValidation definition_cache;
    mutable std::uint64_t definition_cache_revision{};
    std::uint64_t publication_definition_revision{};
    DtcWireLogonCapabilities last_wire_logon_capabilities;
    DtcWireLogonCapabilities pending_wire_logon_capabilities;
    std::size_t pending_logon_response_end{};
    bool pending_logon_response{};
    std::size_t pending_definition_response_end{};
    bool pending_definition_response{};
    std::uint64_t completed_definition_responses{};
    Clock::time_point last_read{}, last_write{}, last_heartbeat{}, next_own_poll{}, next_balance_poll{};
    std::chrono::seconds heartbeat{10};

    Impl(DtcMarketDataSource& s, DtcReadOnlyServerConfig c)
        : source(s), config(std::move(c)), decoder(config.max_frame_bytes) {
        if (config.max_frame_bytes < 16 || config.max_frame_bytes > UINT16_MAX || config.max_queued_bytes < 64 ||
            config.max_queued_bytes > 16 * 1024 * 1024 || config.max_write_bytes_per_poll == 0 ||
            config.max_write_bytes_per_poll > (config.trading ? 256 * 1024u : 4096u) || config.max_depth_levels == 0 ||
            config.max_depth_levels > 20000 || config.idle_timeout.count() <= 0 || config.write_timeout.count() <= 0)
            throw std::invalid_argument("invalid DTC server bounds");
        if (config.require_local_auth && (config.local_username.empty() || config.local_password.empty() ||
                                          config.local_username.size() > kMaxLocalCredentialBytes ||
                                          config.local_password.size() > kMaxLocalCredentialBytes ||
                                          !utf8(config.local_username) || !utf8(config.local_password)))
            throw std::invalid_argument("invalid bounded DTC local credentials");
        if (config.trading && (!config.require_local_auth || config.source_mode != DtcSourceMode::LiveTest ||
                               config.trading->account.empty() || !config.trading->snapshot || !config.trading->fills ||
                               !config.trading->disconnected || !config.trading->reconciled ||
                               !(config.trading->submit || config.trading->take_result
                                     ? config.trading->submit && config.trading->take_result
                                     : config.trading->place && config.trading->move && config.trading->cancel)))
            throw std::invalid_argument("DTC trading requires authenticated TEST owner hooks");
        symbol_id = config.symbol_id;
    }
    void disconnect() {
        const bool notify = config.trading && logged_on;
        close_fd(client);
        orders_generation.reset();
        positions_generation.reset();
        delivered_fills.clear();
        last_own_orders.clear();
        last_own_position.reset();
        for (auto& reply : pending_trade_replies)
            reply.reset();
        next_own_poll = {};
        last_balance.reset();
        next_balance_poll = {};
        decoder.reset();
        output.clear();
        sent = 0;
        negotiated = logged_on = closing = definition = depth_subscribed = trade_subscribed = false;
        definitions_capability_advertised = false;
        market_resync_pending = trades_resync_pending = market_unavailable_notified = crossed_wait =
            crossed_snapshot_requested = false;
        pending_wire_logon_capabilities = {};
        pending_logon_response_end = 0;
        pending_logon_response = false;
        pending_definition_response_end = 0;
        pending_definition_response = false;
        accepted_definition.reset();
        definition_stream_epoch = definition_authority_epoch = definition_witness = 0;
        symbol_id = config.symbol_id;
        trade_symbol_id = 0;
        batch = version = epoch = authority_epoch = 0;
        trade_stream_epoch = trade_cursor = trade_delivery_sequence = 0;
        trade_output_ranges.clear();
        if (notify) {
            try {
                config.trading->disconnected();
            } catch (...) {
            }
        }
    }
    bool queue(std::uint16_t type, const Bytes& body) {
        auto bytes = frame(type, body);
        if (bytes.size() > config.max_frame_bytes || output.size() > config.max_queued_bytes ||
            bytes.size() > config.max_queued_bytes - output.size()) {
            error = "DTC backpressure limit exceeded; fresh connection required";
            disconnect();
            return false;
        }
        if (output.empty())
            last_write = Clock::now();
        output.insert(output.end(), bytes.begin(), bytes.end());
        if (type == 507) {
            pending_definition_response_end = output.size();
            pending_definition_response = true;
        }
        return true;
    }
    bool remove_unsent_trade_frames(bool disconnect_if_partial) {
        for (std::size_t i = trade_output_ranges.size(); i > 0; --i) {
            const auto [begin, end] = trade_output_ranges[i - 1];
            if (sent >= end) {
                trade_output_ranges.erase(trade_output_ranges.begin() + static_cast<std::ptrdiff_t>(i - 1));
                continue;
            }
            if (sent > begin) {
                if (disconnect_if_partial) {
                    error = "public trade frame was partially written during source reset";
                    disconnect();
                    return false;
                }
                continue; // An unsubscribe lets this one in-flight frame finish.
            }
            const auto length = end - begin;
            output.erase(output.begin() + static_cast<std::ptrdiff_t>(begin),
                         output.begin() + static_cast<std::ptrdiff_t>(end));
            const auto adjust_end = [&](bool pending, std::size_t& marker) {
                if (pending && marker >= end)
                    marker -= length;
            };
            adjust_end(pending_logon_response, pending_logon_response_end);
            adjust_end(pending_definition_response, pending_definition_response_end);
            trade_output_ranges.erase(trade_output_ranges.begin() + static_cast<std::ptrdiff_t>(i - 1));
        }
        return true;
    }
    void market_data_reject(std::uint32_t id, std::string_view reason) {
        Bytes p;
        integer(p, 1, id);
        str(p, 2, std::string(reason));
        queue(103, p);
    }
    void retire_public_deals(std::string_view reason, bool disconnect_if_partial = true) {
        const auto id = trade_symbol_id;
        if (!remove_unsent_trade_frames(disconnect_if_partial))
            return;
        trade_subscribed = false;
        trade_symbol_id = 0;
        trade_stream_epoch = trade_cursor = 0;
        if (!reason.empty() && client >= 0) {
            error = std::string(reason);
            market_data_reject(id ? id : symbol_id, reason);
        }
    }
    std::string definition_reason(std::string_view reason, const DtcMarketDataSnapshot* s) const {
        std::string result(reason);
        if (s && s->full_order_log && s->full_order_log_definition_identity && accepted_definition) {
            const auto columns = plaza2::cgate::full_order_log_changed_columns(
                accepted_definition->full_order_log_definition_identity, *s->full_order_log_definition_identity);
            if (!columns.empty())
                result += "; " + columns;
        }
        return result;
    }
    void reject(std::string_view reason, const DtcMarketDataSnapshot* source_state = nullptr, bool reconnect = false) {
        error = definition_reason(reason, source_state);
        // A partially written frame cannot be replaced by a LOGOFF header.
        if (sent) {
            disconnect();
            return;
        }
        // Do not leave stale queued market data ahead of a fencing response.
        output.clear();
        sent = 0;
        trade_output_ranges.clear();
        trade_subscribed = false;
        pending_wire_logon_capabilities = {};
        pending_logon_response_end = 0;
        pending_logon_response = false;
        pending_definition_response_end = 0;
        pending_definition_response = false;
        Bytes p;
        if (source_state) {
            if (!authority(*source_state))
                return;
            integer(p, 1, symbol_id);
            integer(p, 2, 1);
            if (!queue(116, p))
                return;
            p.clear();
        }
        str(p, 1, error);
        integer(p, 2, !(source_state || reconnect));
        if (queue(5, p))
            closing = true;
    }
    static bool usable_flags(const DtcMarketDataSnapshot& s) {
        return s.market_data_display_allowed && s.transport_active && s.aggr_online && s.snapshot_complete &&
               s.book_snapshot_current;
    }
    bool usable(const DtcMarketDataSnapshot& s) const {
        // source_consistent is the online synchronization proof, deliberately
        // false for corroborated late joins. Display permission is separate.
        return usable_flags(s) && definition_validation(s).available();
    }
    std::string source_error(std::string_view detail) const {
        return "source_mode=" + std::string(dtc_source_mode_name(config.source_mode)) + ": " + std::string(detail);
    }
    const DtcSecurityDefinitionValidation& definition_validation(const DtcMarketDataSnapshot& s) const {
        if (!source.capabilities().security_definitions) {
            definition_cache_revision = 0;
            definition_cache = {.definition = std::nullopt,
                                .reason = "source does not support DTC security definitions"};
            return definition_cache;
        }
        if (s.full_order_log && s.definition_revision && s.definition_revision == definition_cache_revision)
            return definition_cache;
        const DtcReplayDefinitionTerms replay_terms{.currency = config.currency,
                                                    .description = config.description,
                                                    .contract_size = config.contract_size,
                                                    .currency_value_per_increment =
                                                        config.currency_value_per_increment};
        definition_cache = validate_dtc_security_definition(s, config.source_mode, replay_terms);
        definition_cache_revision = s.full_order_log ? s.definition_revision : 0;
        return definition_cache;
    }
    void status(const DtcMarketDataSnapshot& s) {
        Bytes p;
        integer(p, 1, usable(s) ? 2 : 1);
        if (!queue(100, p) || config.trading)
            return;
        // Standard GENERAL_LOG_MESSAGE field 3, valid UTF-8, explicit source
        // authority disclosure. Consumers must not infer order authorization.
        p.clear();
        str(p, 3,
            std::string("source_mode=") + std::string(dtc_source_mode_name(config.source_mode)) +
                ";authority=" + std::string(session_ready_witness_kind_name(s.session_ready_witness_kind)) +
                ";transport_active=" + (s.transport_active ? "true" : "false") +
                ";snapshot_current=" + (usable(s) ? "true" : "false") +
                ";order_entry_allowed=false;accounts=false;positions=false;orders=false");
        queue(701, p);
    }
    bool authority(const DtcMarketDataSnapshot& s, std::uint64_t empty_batch = 0) {
        Bytes p;
        auto boolean = [](bool value) { return value ? "true" : "false"; };
        const auto name = session_ready_witness_kind_name(s.session_ready_witness_kind);
        auto json = std::string("moex.source_authority.v1 {\"symbol_id\":") + std::to_string(symbol_id) +
                    ",\"source_mode\":\"" + std::string(dtc_source_mode_name(config.source_mode)) +
                    "\",\"stream_epoch\":" + std::to_string(s.stream_epoch) +
                    ",\"aggr_online\":" + boolean(s.aggr_online) +
                    ",\"book_snapshot_current\":" + boolean(s.book_snapshot_current) +
                    ",\"session_ready_witness_kind\":\"" + plaza2::cgate::text::json_escape_utf8(name) +
                    "\",\"market_data_display_allowed\":" + boolean(s.market_data_display_allowed) +
                    ",\"order_entry_allowed\":false,\"exchange_confirmed\":false";
        if (s.full_order_log)
            json += std::string(",\"source_kind\":\"full_order_log\",\"book_state\":\"") +
                    (s.crossed_book                   ? "crossed"
                     : !s.market_data_display_allowed ? "unavailable"
                     : empty_batch || s.empty_book    ? "empty"
                                                      : "nonempty") +
                    "\",\"definition_revision\":" + std::to_string(s.definition_revision);
        if (s.full_order_log && s.full_order_log_definition_identity) {
            const auto& id = *s.full_order_log_definition_identity;
            if (id.complete && id.instrument && id.instrument->has_current_status && id.session &&
                id.session->has_current_status)
                json += ",\"session_status\":" + std::to_string(id.session->current_status) +
                        ",\"instrument_status\":" + std::to_string(id.instrument->current_status);
        }
        if (empty_batch)
            json += ",\"depth_snapshot\":{\"empty\":true,\"dtc_batch_sequence\":" + std::to_string(empty_batch) +
                    ",\"source_snapshot_version\":" + std::to_string(s.source_snapshot_version) +
                    ",\"snapshot_watermark\":" + std::to_string(s.snapshot_watermark) +
                    ",\"level_count\":0,\"exchange_moment_ns\":" + std::to_string(s.exchange_moment_ns) + "}";
        str(p, 1, json + "}");
        integer(p, 2, 0);
        return queue(kDtcSourceAuthorityMessage, p);
    }
    bool definition_matches(const DtcMarketDataSnapshot& s, bool* authority_sent = nullptr) {
        const auto& current = definition_validation(s).definition;
        if (!accepted_definition || !current)
            return false;
        if (s.full_order_log &&
            (s.stream_epoch != definition_stream_epoch || s.market_data_authority_epoch != definition_authority_epoch ||
             witness_number(s.session_ready_witness_kind) != definition_witness))
            return false;
        if (current == accepted_definition)
            return true;
        if (!s.full_order_log || !s.definition_revision || (!usable_flags(s) && !s.crossed_only))
            return false;
        const auto change = full_order_log_definition_change(*accepted_definition, *current);
        const auto& previous = accepted_definition->full_order_log_definition_identity;
        const auto& next = current->full_order_log_definition_identity;
        if (change.empty())
            return false;
        const auto columns = plaza2::cgate::full_order_log_changed_columns(previous, next);
        // Metadata acknowledgement only. Do not touch private reconciliation,
        // trading fences, stream epoch, trade cursor or depth/batch sequences.
        if (!authority(s))
            return false;
        std::string message = "FullOrderLog REFDATA change=" + std::string(change) +
                              ";definition_revision=" + std::to_string(s.definition_revision) +
                              ";session_repl_rev=" + std::to_string(accepted_definition->session_provenance.repl_rev) +
                              "->" + std::to_string(current->session_provenance.repl_rev);
        const auto status_change = [&](const char* column, auto old_value, auto new_value) {
            if (old_value != new_value)
                message +=
                    ";" + std::string(column) + "=" + std::to_string(old_value) + "->" + std::to_string(new_value);
        };
        status_change("instrument_status", previous.instrument->current_status, next.instrument->current_status);
        status_change("session_status", previous.session->current_status, next.session->current_status);
        status_change("session.state", previous.session->state, next.session->state);
        status_change("fut_sess_contents.state", previous.instrument->current_session_state,
                      next.instrument->current_session_state);
        if (!columns.empty())
            message += "; " + columns;
        Bytes provenance;
        str(provenance, 3, message);
        if (!queue(701, provenance))
            return false;
        if (authority_sent)
            *authority_sent = true;
        accepted_definition = *current;
        return true;
    }
    bool withhold_crossed(const DtcMarketDataSnapshot& s) {
        if (!s.full_order_log || !s.crossed_book)
            return false;
        bool authority_sent = false;
        if (!s.crossed_only || !s.stream_epoch || !s.source_snapshot_version || !s.transport_active || !s.aggr_online ||
            !s.snapshot_complete || !s.refdata_metadata_current || s.symbol != symbol || s.isin_id != isin ||
            s.underlying_board != underlying_board || s.min_step != tick || !definition_matches(s, &authority_sent)) {
            reject("source authority or metadata changed during crossing; fresh session required", &s);
        } else if (crossed_wait || authority_sent || authority(s)) {
            crossed_wait = true;
            market_resync_pending |= depth_subscribed;
        }
        return true;
    }
    void snapshot(const DtcMarketDataSnapshot& s) {
        if (withhold_crossed(s))
            return;
        if (!usable(s)) {
            if (s.full_order_log)
                reject("source authority or metadata changed; fresh session required", &s);
            else
                reject("source authority unavailable; fresh session required");
            return;
        }
        if (s.symbol != symbol || s.underlying_board != underlying_board || s.min_step != tick || s.isin_id != isin ||
            !definition_matches(s)) {
            reject(definition_reason("source metadata changed; fresh definition required", &s));
            return;
        }
        if ((!s.full_order_log && s.levels.empty()) || s.levels.size() > config.max_depth_levels * 2 ||
            !s.stream_epoch || !s.source_snapshot_version) {
            reject(source_error("invalid depth snapshot"));
            return;
        }
        auto rows = s.levels;
        std::set<std::uint64_t> ids;
        for (const auto& row : rows) {
            if ((row.side != DtcDepthSide::Bid && row.side != DtcDepthSide::Ask) || row.volume <= 0 ||
                (!s.full_order_log && (!row.source_row_id || !row.source_sequence || row.source_sequence > INT64_MAX ||
                                       !ids.insert(row.source_row_id).second))) {
                reject(source_error("invalid row identity or quantity"));
                return;
            }
        }
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            if (a.side != b.side)
                return a.side < b.side;
            return a.side == DtcDepthSide::Bid ? a.price_scaled > b.price_scaled : a.price_scaled < b.price_scaled;
        });
        std::array<std::size_t, 3> counts{};
        rows.erase(std::remove_if(rows.begin(), rows.end(),
                                  [&](const auto& r) { return ++counts[static_cast<unsigned>(r.side)] > depth_limit; }),
                   rows.end());
        std::array<float, 3> previous{};
        counts = {};
        std::uint64_t next_batch = batch + 1;
        if (!next_batch) {
            reject("DTC batch overflow");
            return;
        }
        // Stage an entire batch before queuing any bytes. A capacity failure
        // closes the socket; a partial batch can never acquire a final marker.
        Bytes staged;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const auto& r = rows[i];
            auto side = static_cast<unsigned>(r.side);
            const auto price = static_cast<float>(static_cast<double>(r.price_scaled) / 100000.0);
            if (!std::isfinite(price) ||
                (counts[side] && (side == 1 ? price >= previous[side] : price <= previous[side]))) {
                reject("DTC float price collision or invalid level ordering");
                return;
            }
            previous[side] = price;
            Bytes p;
            integer(p, 1, symbol_id);
            real(p, 2, price);
            float wire_quantity{};
            if (!exact_dtc_quantity(r.volume, wire_quantity)) {
                reject("DTC depth quantity is not exactly representable as float32");
                return;
            }
            real(p, 3, wire_quantity);
            integer(p, 5, ++counts[side]);
            integer(p, 6, side);
            integer(p, 7, i + 1 == rows.size() ? 1 : i == 0 ? 3 : 2);
            // Exchange time is source time; no fabricated ingress timestamps.
            integer(p, 9, r.exchange_moment_ns / 1000000);
            integer(p, 11, s.stream_epoch);
            integer(p, 12, next_batch);
            integer(p, 13, s.source_snapshot_version);
            integer(p, 14, s.snapshot_watermark);
            integer(p, 15, rows.size());
            integer(p, 18, s.source_snapshot_hash);
            if (!s.full_order_log) {
                integer(p, 19, r.source_sequence);
                integer(p, 20, r.source_row_id);
            }
            auto f = frame(145, p);
            if (f.size() > config.max_frame_bytes || staged.size() + f.size() > config.max_queued_bytes) {
                error = "DTC snapshot exceeds queue bounds";
                disconnect();
                return;
            }
            staged.insert(staged.end(), f.begin(), f.end());
        }
        // Feed/symbol AVAILABLE precedes authority, which precedes depth.
        Bytes available;
        integer(available, 1, 2);
        if (!queue(100, available))
            return;
        available.clear();
        integer(available, 1, symbol_id);
        integer(available, 2, 2);
        if (!queue(116, available) || !authority(s, rows.empty() ? next_batch : 0))
            return;
        if (staged.size() > config.max_queued_bytes - output.size()) {
            error = "DTC snapshot backpressure";
            disconnect();
            return;
        }
        if (output.empty())
            last_write = Clock::now();
        output.insert(output.end(), staged.begin(), staged.end());
        batch = next_batch;
        version = s.source_snapshot_version;
        epoch = s.stream_epoch;
        authority_epoch = s.market_data_authority_epoch;
        witness = witness_number(s.session_ready_witness_kind);
        publication_definition_revision = s.definition_revision;
    }
    void publish_depth_commit() {
        commit_to_queue_ns = 0;
        if (client < 0 || !logged_on || closing || (!depth_subscribed && !trade_subscribed) ||
            !source.incremental_depth())
            return;
        const StatusSnapshot status(source);
        const auto& s = status.get();
        if (withhold_crossed(s))
            return;
        if (crossed_wait && (!usable(s) || !definition_matches(s))) {
            reject("source lost during crossed-book recovery; fresh session required", &s);
            return;
        }
        if (!depth_subscribed || market_resync_pending)
            return;
        if (s.full_order_log && s.definition_revision && accepted_definition && usable_flags(s) &&
            s.source_snapshot_version == version && s.stream_epoch == epoch &&
            s.market_data_authority_epoch == authority_epoch &&
            witness_number(s.session_ready_witness_kind) == witness &&
            s.definition_revision == publication_definition_revision)
            return;
        if (!usable(s) || !definition_matches(s) || s.market_data_authority_epoch != authority_epoch ||
            s.stream_epoch != epoch || witness_number(s.session_ready_witness_kind) != witness) {
            reject("source authority or metadata changed; fresh session required", &s);
            return;
        }
        publication_definition_revision = s.definition_revision;
        if (s.source_snapshot_version == version)
            return;
        if (version == UINT64_MAX || s.source_snapshot_version != version + 1) {
            if (config.trading) {
                market_resync_pending = true;
                market_unavailable_notified = false;
            } else
                reject("FullOrderLog commit was missed; fresh snapshot required", &s);
            return;
        }
        const auto changes = source.depth_changes();
        const auto next_batch = batch + 1;
        if (!next_batch) {
            reject("DTC batch overflow");
            return;
        }
        Bytes staged;
        for (std::size_t i = 0; i < changes.size(); ++i) {
            const auto& level = changes[i];
            const float price = static_cast<float>(static_cast<double>(level.price_scaled) / 100000.0);
            float quantity{};
            if (!std::isfinite(price) || level.volume < 0 ||
                (level.volume && !exact_dtc_quantity(level.volume, quantity)) ||
                (level.side != DtcDepthSide::Bid && level.side != DtcDepthSide::Ask) || !level.depth_level ||
                level.depth_level > depth_limit) {
                reject("FullOrderLog incremental price or quantity cannot be represented by DTC");
                return;
            }
            Bytes p;
            integer(p, 1, symbol_id);
            integer(p, 2, level.exchange_moment_ns / 1000000);
            real(p, 3, price);
            real(p, 4, quantity);
            integer(p, 5, static_cast<unsigned>(level.side));
            integer(p, 6, level.volume ? 1 : 2); // replace/delete the committed position
            integer(p, 9, level.depth_level);
            integer(p, 8, i + 1 == changes.size() ? 1 : i == 0 ? 3 : 2);
            integer(p, 13, s.stream_epoch);
            integer(p, 14, next_batch);
            integer(p, 15, s.source_snapshot_version);
            auto f = frame(140, p);
            if (f.size() > config.max_frame_bytes || f.size() > config.max_queued_bytes - staged.size()) {
                reject("FullOrderLog commit exceeds DTC queue bounds");
                return;
            }
            staged.insert(staged.end(), f.begin(), f.end());
        }
        if (staged.size() > config.max_queued_bytes - output.size()) {
            if (config.trading) {
                market_resync_pending = true;
                market_unavailable_notified = false;
            } else
                reject("FullOrderLog commit backpressure; fresh snapshot required", &s);
            return;
        }
        if (!staged.empty()) {
            if (output.empty())
                last_write = Clock::now();
            output.insert(output.end(), staged.begin(), staged.end());
            batch = next_batch;
            if (s.committed_at != Clock::time_point{})
                commit_to_queue_ns =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - s.committed_at).count();
        }
        version = s.source_snapshot_version;
    }
    void resync_market() noexcept {
        market_resync_pending |= depth_subscribed;
        trades_resync_pending |= trade_subscribed;
        market_unavailable_notified = false;
    }
    void poll_market_resync() {
        // Finish any partially written wire frame and preserve queued order replies.
        // A non-reading peer still hits the normal bounded socket timeout.
        if (crossed_wait) {
            const StatusSnapshot status(source);
            const auto& s = status.get();
            if (withhold_crossed(s))
                return;
            if (!usable(s) || !definition_matches(s)) {
                reject("source lost during crossed-book recovery; fresh session required", &s);
                return;
            }
            if (!output.empty())
                return;
            crossed_wait = false;
            if (std::exchange(crossed_snapshot_requested, false) && !depth_subscribed) {
                snapshot(source.snapshot());
                return;
            }
            if (!depth_subscribed) {
                market_resync_pending = false;
                if (!authority(s))
                    return;
            }
        }
        if (!output.empty())
            return;
        if (trades_resync_pending) {
            trades_resync_pending = false;
            retire_public_deals("public trade backlog lost; redefine the subscription", false);
        }
        if (!market_resync_pending || !depth_subscribed || client < 0)
            return;
        auto current = source.snapshot();
        if (usable(current) && definition_matches(current)) {
            market_resync_pending = false;
            snapshot(current);
        } else if (!market_unavailable_notified) {
            current.market_data_display_allowed = false;
            market_unavailable_notified = true;
            authority(current);
        }
    }
    void poll_public_deals() {
        if (!source.capabilities().market_data) {
            retire_public_deals("public trade publisher became unavailable");
            return;
        }

        std::optional<StatusSnapshot> current_status;
        try {
            current_status.emplace(source);
        } catch (...) {
            retire_public_deals("current target metadata unavailable; redefine the subscription");
            return;
        }
        const auto& current = current_status->get();
        if (withhold_crossed(current) || crossed_wait)
            return; // Hold the cursor. The normal overflow check explicitly retires a lost backlog.

        plaza2::cgate::Plaza2PublicDealsSnapshot deals;
        try {
            deals = source.public_deals(trade_cursor);
        } catch (...) {
            retire_public_deals("public trade source failed; redefine the subscription");
            return;
        }
        if (!deals.online || !deals.valid || !deals.stream_epoch || !deals.lifenum) {
            retire_public_deals("public trade source unavailable; redefine the subscription");
            return;
        }
        if (deals.stream_epoch != trade_stream_epoch) {
            retire_public_deals("public trade stream epoch changed; redefine the subscription");
            return;
        }
        if ((deals.first_sequence && deals.first_sequence > deals.last_sequence) ||
            deals.last_sequence < trade_cursor) {
            retire_public_deals("public trade sequence state is inconsistent; redefine the subscription");
            return;
        }
        if (trade_cursor != UINT64_MAX && deals.first_sequence > trade_cursor + 1) {
            retire_public_deals("public trade ring overflow; events were lost; redefine the subscription");
            return;
        }

        if (!definition || !definition_matches(current) || current.symbol != symbol ||
            current.underlying_board != underlying_board || current.min_step != tick || current.isin_id != isin ||
            current.session_id != accepted_definition->session_id ||
            current.isin_id != accepted_definition->security_identifier) {
            retire_public_deals("current target, session, or definition changed; redefine the subscription");
            return;
        }

        std::uint64_t next_capture_sequence = trade_cursor;
        std::uint64_t next_delivery_sequence = trade_delivery_sequence;
        std::vector<Bytes> staged;
        std::size_t staged_bytes = 0;
        std::uint64_t prior_sequence = 0;
        const auto bad_stream = [&](std::string_view reason) { retire_public_deals(reason); };
        for (const auto& deal : deals.trades) {
            if (!deal.sequence || deal.sequence <= prior_sequence || deal.stream_epoch != deals.stream_epoch ||
                (deals.first_sequence && deal.sequence < deals.first_sequence) ||
                (deals.last_sequence && deal.sequence > deals.last_sequence)) {
                bad_stream("public trade ring contains invalid event identity; redefine the subscription");
                return;
            }
            prior_sequence = deal.sequence;
            if (deal.sequence <= trade_cursor)
                continue; // Compatibility with small test sources that ignore after_sequence.
            if (next_capture_sequence == UINT64_MAX || deal.sequence != next_capture_sequence + 1) {
                bad_stream("public trade ring has a sequence gap; events were lost; redefine the subscription");
                return;
            }
            constexpr std::int64_t kMaxExactlyRepresentableDoubleInteger = INT64_C(9007199254740992);
            if (deal.deal_id <= 0 || !deal.repl_id || deal.repl_rev <= 0 || !deal.lifenum ||
                deal.lifenum != deals.lifenum || deal.session_id != accepted_definition->session_id ||
                deal.isin_id != accepted_definition->security_identifier || deal.isin_id != current.isin_id ||
                deal.at_bid_or_ask < 0 || deal.at_bid_or_ask > 2 || deal.quantity <= 0 ||
                deal.quantity > kMaxExactlyRepresentableDoubleInteger || deal.moment_ns == 0 ||
                deal.moment_ns > static_cast<std::uint64_t>(INT64_MAX) || deal.price.size() > 64 ||
                deal.received_at_unix_ns == 0 || deal.received_at_unix_ns > static_cast<std::uint64_t>(INT64_MAX)) {
                bad_stream("public trade contains invalid price, quantity, side, or source clock");
                return;
            }
            const auto parsed_price = plaza2::private_state::parse_session_decimal(deal.price);
            if (!parsed_price || parsed_price->units <= 0 || parsed_price->units != deal.price_scaled) {
                bad_stream("public trade price text does not match its scaled price");
                return;
            }
            if (next_delivery_sequence == UINT64_MAX) {
                bad_stream("DTC public trade delivery sequence overflow");
                return;
            }

            Bytes payload;
            integer(payload, 1, trade_symbol_id);
            integer(payload, 2, static_cast<std::uint32_t>(deal.at_bid_or_ask));
            real64(payload, 3,
                   static_cast<double>(parsed_price->units) /
                       static_cast<double>(plaza2::private_state::SessionDecimal::scale));
            real64(payload, 4, static_cast<double>(deal.quantity));
            real64(payload, 5, static_cast<double>(deal.moment_ns) / 1000000000.0);
            integer(payload, 6, deal.stream_epoch);
            integer(payload, 7, ++next_delivery_sequence);
            str(payload, 8, std::to_string(deal.deal_id));
            integer(payload, 9, deal.sequence);
            integer(payload, 10, deal.moment_ns); // Signed int64, range checked above.
            integer(payload, 11, 0);              // Engine ingress clock is not supplied by the native projector.
            integer(payload, 12, 0);              // Engine emit clock is not supplied by the native projector.
            integer(payload, 13, deal.repl_id);
            integer(payload, 14, static_cast<std::uint64_t>(deal.repl_rev));
            integer(payload, 15, deal.lifenum);
            integer(payload, 16, static_cast<std::uint64_t>(static_cast<std::int64_t>(deal.session_id)));
            integer(payload, 17, static_cast<std::uint64_t>(deal.isin_id));
            integer(payload, 18, deal.received_at_unix_ns);
            integer(payload, 19, deal.moment); // Decoded MOEX calendar-seconds counter, not literal P2TIME bytes.
            integer(payload, 20, deal.moment_ns);
            integer(payload, 21, deal.xstatus_buy);
            integer(payload, 22, deal.xstatus_sell);
            auto encoded = frame(static_cast<std::uint16_t>(DtcMessageType::MarketDataUpdateTrade), payload);
            if (encoded.size() > config.max_frame_bytes || encoded.size() > config.max_queued_bytes ||
                staged_bytes > config.max_queued_bytes - encoded.size()) {
                bad_stream("public trade batch exceeds DTC queue bounds; redefine the subscription");
                return;
            }
            staged_bytes += encoded.size();
            staged.push_back(std::move(encoded));
            next_capture_sequence = deal.sequence;
        }
        if (next_capture_sequence != deals.last_sequence) {
            bad_stream("public trade ring omitted committed events; events were lost; redefine the subscription");
            return;
        }
        if (staged.empty())
            return;
        if (output.size() > config.max_queued_bytes || staged_bytes > config.max_queued_bytes - output.size()) {
            retire_public_deals("public trade output queue overflow; events were lost; redefine the subscription");
            return;
        }
        if (output.empty())
            last_write = Clock::now();
        for (auto& encoded : staged) {
            const auto begin = output.size();
            output.insert(output.end(), encoded.begin(), encoded.end());
            trade_output_ranges.emplace_back(begin, output.size());
        }
        trade_cursor = next_capture_sequence;
        trade_delivery_sequence = next_delivery_sequence;
    }
    bool trade_reconciled(std::uint64_t generation) const noexcept {
        return config.trading && orders_generation == generation && positions_generation == generation;
    }
    void trade_reconciliation_completed(std::uint64_t generation) {
        if (!trade_reconciled(generation))
            return;
        delivered_fills.clear();
        if (const auto fills = config.trading->fills())
            for (const auto& fill : *fills)
                delivered_fills.insert(fill.execution_id);
        config.trading->reconciled();
    }
    bool trade_definition_current() {
        if (!accepted_definition)
            return false;
        const StatusSnapshot status(source);
        if (status.get().full_order_log)
            return definition_matches(status.get());
        const auto& current = definition_validation(status.get());
        return current.definition && current.definition->definition_version == accepted_definition->definition_version;
    }
    std::string trade_symbol() const {
        return accepted_definition ? accepted_definition->symbol : std::string{};
    }
    bool trade_account(std::string_view requested) const {
        return requested.empty() || requested == config.trading->account;
    }
    bool send_trade_reject(std::uint16_t type, std::uint64_t id, std::string reason) {
        Bytes body;
        integer(body, 1, id);
        str(body, 2, reason);
        return queue(type, body);
    }
    bool send_order(const DtcOwnOrder& order, unsigned reason, std::uint64_t request = 0, std::size_t total = 1,
                    std::size_t index = 1, bool empty = false, const DtcOwnFill* fill = nullptr) {
        Bytes body;
        integer(body, 1, request);
        integer(body, 2, total);
        integer(body, 3, index);
        str(body, 4, trade_symbol());
        str(body, 5, std::string(kDtcMoexSpectraExchange));
        str(body, 7, order.server_id);
        str(body, 8, order.client_id);
        str(body, 9, order.native_id);
        integer(body, 10, order_status(order.state));
        integer(body, 11, reason);
        integer(body, 12, 2);
        integer(body, 13, static_cast<unsigned>(order.side));
        if (const auto price = plaza2::private_state::parse_session_decimal(order.price))
            real64(body, 14, static_cast<double>(price->units) / 100000.0);
        integer(body, 16, order.ioc ? 4 : 1);
        real64(body, 18, static_cast<double>(order.quantity));
        if (order.fill_baseline_known)
            real64(body, 19, static_cast<double>(order.filled));
        real64(body, 20, static_cast<double>(order.remaining));
        if (fill) {
            if (const auto price = plaza2::private_state::parse_session_decimal(fill->price))
                real64(body, 22, static_cast<double>(price->units) / 100000.0);
            const auto milliseconds = fill->exchange_time_ns
                                          ? fill->exchange_time_ns / 1'000'000
                                          : static_cast<std::uint64_t>(fill->timestamp_seconds) * 1'000;
            fixed64(body, 23, milliseconds);
            real64(body, 24, static_cast<double>(fill->quantity));
            str(body, 25, fill->execution_id);
        }
        str(body, 26, config.trading->account);
        str(body, 27, order.error);
        if (empty)
            integer(body, 28, 1);
        return queue(301, body);
    }
    bool send_position(std::int64_t position, std::uint64_t request, bool unsolicited) {
        Bytes body;
        integer(body, 1, request);
        integer(body, 2, 1);
        integer(body, 3, 1);
        str(body, 4, trade_symbol());
        str(body, 5, std::string(kDtcMoexSpectraExchange));
        real64(body, 6, static_cast<double>(position));
        str(body, 9, config.trading->account);
        integer(body, 10, !unsolicited && position == 0);
        integer(body, 11, unsolicited);
        return queue(306, body);
    }
    bool send_balance(const DtcOwnBalance& balance, std::uint64_t request, bool unsolicited) {
        Bytes body;
        integer(body, 1, request);
        real64(body, 2, static_cast<double>(balance.total_kopecks) / 100.0);
        real64(body, 3, static_cast<double>(balance.free_kopecks) / 100.0);
        str(body, 4, "RUB");
        str(body, 5, config.trading->account);
        real64(body, 7, static_cast<double>(balance.blocked_kopecks) / 100.0);
        integer(body, 8, 1);
        integer(body, 9, 1);
        integer(body, 11, unsolicited);
        if (!queue(600, body))
            return false;
        last_balance = balance;
        return true;
    }
    void publish_balance() {
        if (!logged_on || closing || !config.trading || !config.trading->balance)
            return;
        const auto now = Clock::now();
        if (now < next_balance_poll)
            return;
        next_balance_poll = now + std::chrono::milliseconds(250);
        const auto balance = config.trading->balance();
        if (!balance)
            last_balance.reset();
        else if (balance != last_balance)
            send_balance(*balance, 0, true);
    }
    void publish_command_result(bool cancel) {
        if (!config.trading || !config.trading->take_result)
            return;
        const auto error = config.trading->take_result(cancel);
        auto& pending = pending_trade_replies[cancel];
        if (!error || !pending)
            return;
        const auto reply = std::exchange(pending, std::nullopt);
        if (!logged_on || closing)
            return;
        const auto state = config.trading->snapshot();
        const auto order = std::find_if(state.orders.begin(), state.orders.end(), [&](const auto& current) {
            return current.client_id == reply->client_id &&
                   (reply->server_id.empty() || current.server_id == reply->server_id);
        });
        const bool add = reply->kind == DtcTradeCommand::Kind::Add;
        if (!error->empty() && add && order != state.orders.end()) {
            auto update = *order;
            update.error = "duplicate ClientOrderID; no new order";
            send_order(update, 3);
        } else if (!error->empty()) {
            const auto include_order = !add && order != state.orders.end();
            DtcOwnOrder update = include_order ? *order : DtcOwnOrder{};
            update.client_id = reply->client_id;
            if (!include_order)
                update.state = add ? OrderState::Rejected : OrderState::Unknown;
            update.error = *error;
            send_order(update, add ? 8 : reply->kind == DtcTradeCommand::Kind::Move ? 10 : 9);
        } else if (order != state.orders.end()) {
            const auto reason = add && order->state == OrderState::Rejected ? 8 : 3;
            if (send_order(*order, reason))
                last_own_orders.insert_or_assign(order->server_id, *order);
        }
    }
    bool trading_frame(std::uint16_t type, const Proto& p) {
        if (!config.trading)
            return false;
        const auto& trading = *config.trading;
        if (type == 400) {
            Bytes body;
            integer(body, 1, 1);
            integer(body, 2, 1);
            str(body, 3, trading.account);
            integer(body, 4, p.number(1));
            queue(401, body);
            return true;
        }
        if (type == 601) {
            const auto request = p.number(1);
            if (!trade_account(p.text(2))) {
                send_trade_reject(602, request, "invalid trade account");
                return true;
            }
            const auto balance = trading.balance ? trading.balance() : std::nullopt;
            if (balance) {
                send_balance(*balance, request, false);
            } else {
                last_balance.reset();
                send_trade_reject(602, request, "current PART account balance unavailable");
            }
            return true;
        }
        if (type != 300 && type != 305 && type != 303 && type != 208 && type != 203 && type != 204)
            return false;
        const auto state = trading.snapshot();
        if (type == 300) {
            const auto request = p.number(1);
            const auto target = p.text(3);
            if (!trade_definition_current() || !state.orders_current || !trade_account(p.text(4))) {
                send_trade_reject(302, request, "current order snapshot unavailable");
                return true;
            }
            std::vector<const DtcOwnOrder*> open;
            for (const auto& order : state.orders)
                if (!terminal(order.state) && (target.empty() || target == order.server_id))
                    open.push_back(&order);
            if (open.empty()) {
                if (!send_order({}, 1, request, 1, 1, true))
                    return true;
            }
            for (std::size_t i = 0; i < open.size(); ++i)
                if (!send_order(*open[i], 1, request, open.size(), i + 1))
                    return true;
            if (target.empty()) {
                last_own_orders.clear();
                for (const auto& order : state.orders)
                    last_own_orders.emplace(order.server_id, order);
                const bool was_reconciled = trade_reconciled(state.generation);
                orders_generation = state.generation;
                if (!was_reconciled)
                    trade_reconciliation_completed(state.generation);
            }
            return true;
        }
        if (type == 305) {
            const auto request = p.number(1);
            if (!trade_definition_current() || !state.position || !trade_account(p.text(2))) {
                send_trade_reject(307, request, "current position snapshot unavailable");
                return true;
            }
            if (send_position(*state.position, request, false)) {
                last_own_position = state.position;
                const bool was_reconciled = trade_reconciled(state.generation);
                positions_generation = state.generation;
                if (!was_reconciled)
                    trade_reconciliation_completed(state.generation);
            }
            return true;
        }
        if (type == 303) {
            const auto request = p.number(1);
            if (!trade_definition_current() || !state.fills_current || !trade_account(p.text(4)) || p.number(3) != 1 ||
                p.fixed(5)) {
                send_trade_reject(308, request, "only the current verified fill history is available");
                return true;
            }
            auto fills = trading.fills();
            if (!fills) {
                send_trade_reject(308, request, "fill history unavailable");
                return true;
            }
            const auto target = p.text(2);
            if (!target.empty())
                std::erase_if(*fills, [&](const auto& fill) { return fill.server_id != target; });
            const auto total = std::max<std::size_t>(1, fills->size());
            for (std::size_t i = 0; i < total; ++i) {
                Bytes body;
                integer(body, 1, request);
                integer(body, 2, total);
                integer(body, 3, i + 1);
                str(body, 12, trading.account);
                if (fills->empty()) {
                    integer(body, 14, 1);
                } else {
                    const auto& fill = (*fills)[i];
                    const auto price = plaza2::private_state::parse_session_decimal(fill.price);
                    if (!price) {
                        disconnect();
                        return true;
                    }
                    str(body, 4, trade_symbol());
                    str(body, 5, std::string(kDtcMoexSpectraExchange));
                    str(body, 6, fill.server_id);
                    integer(body, 7, static_cast<unsigned>(fill.side));
                    real64(body, 8, static_cast<double>(price->units) / 100000.0);
                    fixed64(body, 9, static_cast<std::uint64_t>(fill.timestamp_seconds));
                    real64(body, 10, static_cast<double>(fill.quantity));
                    str(body, 11, fill.execution_id);
                    str(body, 20, fill.native_id);
                }
                if (!queue(304, body))
                    return true;
            }
            return true;
        }
        const bool add = type == 208, move = type == 204;
        const auto client_id = p.text(add ? 4 : 2);
        const auto server_id = add ? std::string{} : p.text(1);
        const auto order = std::find_if(state.orders.begin(), state.orders.end(), [&](const auto& own) {
            return own.client_id == client_id && (add || own.server_id == server_id);
        });
        const auto refuse = [&](std::string reason) {
            DtcOwnOrder reply = order == state.orders.end() ? DtcOwnOrder{} : *order;
            reply.client_id = client_id;
            if (add)
                reply.state = OrderState::Rejected;
            else if (order == state.orders.end())
                reply.state = OrderState::Unknown;
            reply.error = std::move(reason);
            send_order(reply, add ? 8 : move ? 10 : 9);
            return true;
        };
        if (!trade_account(p.text(add ? 3 : move ? 12 : 3)))
            return refuse("invalid trade account");
        if (add && order != state.orders.end()) {
            auto update = *order;
            update.error = "duplicate ClientOrderID; no new order";
            send_order(update, 3);
            return true;
        }
        if ((add || move) && (!trade_reconciled(state.generation) || !state.orders_current || !state.position ||
                              !trade_definition_current()))
            return refuse("reconcile open orders and positions before entry");
        const auto defer = [&](DtcTradeCommand command) {
            if (command.kind != DtcTradeCommand::Kind::Cancel) {
                command.source_epoch = source.status_snapshot().stream_epoch;
                command.phase_generation = state.phase_generation;
            }
            const bool cancel = command.kind == DtcTradeCommand::Kind::Cancel;
            auto& pending = pending_trade_replies[cancel];
            if (pending || !trading.submit(command))
                return refuse(cancel ? "DTC cancel already in progress" : "DTC entry command already in progress");
            pending = std::move(command);
            return true;
        };
        if (add) {
            const auto side = p.number(6), tif = p.number(10);
            const auto price = trade_price(p.decimal(7), p.text(17));
            const auto qty = trade_quantity(p.decimal(9));
            if (p.text(1) != trade_symbol() || p.text(2) != kDtcMoexSpectraExchange || p.number(5) != 2 ||
                (side != 1 && side != 2) || (tif != 1 && tif != 4) || p.fixed(11) || p.number(12) > 1 || p.number(13) ||
                p.number(15) || p.decimal(16) ||
                (p.decimal(8) != 0 && p.decimal(8) != std::numeric_limits<double>::max()) || !p.text(18).empty() ||
                p.decimal(19) || !price || !qty || *qty == 0 || !trade_client_id(client_id))
                return refuse("Day/IOC single limit order required");
            if (trading.submit)
                return defer({.kind = DtcTradeCommand::Kind::Add,
                              .client_id = client_id,
                              .price = *price,
                              .side = static_cast<plaza2_trade::Plaza2TradeSide>(side),
                              .quantity = *qty,
                              .ioc = tif == 4,
                              .automated = p.number(12) == 1,
                              .snapshot_generation = state.generation});
            if (const auto error = trading.place(client_id, static_cast<plaza2_trade::Plaza2TradeSide>(side), tif == 4,
                                                 *price, *qty, p.number(12) == 1);
                !error.empty())
                return refuse(error);
        } else {
            if (order == state.orders.end() || !order->dtc_owned || terminal(order->state))
                return refuse("unknown, read-only or terminal DTC order");
            if (!move) {
                if (trading.submit)
                    return defer(
                        {.kind = DtcTradeCommand::Kind::Cancel, .client_id = client_id, .server_id = server_id});
                if (const auto error = trading.cancel(server_id); !error.empty())
                    return refuse(error);
            } else {
                if (order->automated)
                    return refuse("DTC cancel-replace has no automation flag for this order; cancel remains available");
                if (p.number(7) || p.number(9) || p.number(10) || p.number(11) || !p.text(14).empty() ||
                    p.number(6) > 1)
                    return refuse("unsupported cancel-replace fields");
                const bool price_set = p.number(6) == 1;
                if (!price_set && (p.fields.contains(3) || p.fields.contains(13)))
                    return refuse("replacement price requires Price1IsSet");
                const auto qty = trade_quantity(p.decimal(5));
                const auto price =
                    price_set ? trade_price(p.decimal(3), p.text(13)) : std::optional<std::string>{order->price};
                if (!qty || !price || !order->fill_baseline_known || order->quantity > INT32_MAX)
                    return refuse("invalid replacement or incomplete execution baseline");
                const auto quantity = *qty ? *qty : static_cast<std::int32_t>(order->quantity);
                const auto previous = plaza2::private_state::parse_session_decimal(order->price);
                const auto replacement = plaza2::private_state::parse_session_decimal(*price);
                if (!previous || !replacement)
                    return refuse("current or replacement price is unavailable");
                if (quantity == order->quantity && replacement->units == previous->units)
                    return refuse("replacement does not change price or quantity");
                if (trading.submit)
                    return defer({.kind = DtcTradeCommand::Kind::Move,
                                  .client_id = client_id,
                                  .server_id = server_id,
                                  .price = *price,
                                  .quantity = quantity,
                                  .snapshot_generation = state.generation});
                if (const auto error = trading.move(server_id, *price, quantity); !error.empty())
                    return refuse(error);
            }
        }
        const auto next = trading.snapshot();
        const auto updated = std::find_if(next.orders.begin(), next.orders.end(),
                                          [&](const auto& own) { return own.client_id == client_id; });
        if (updated != next.orders.end()) {
            const auto reason = add && updated->state == OrderState::Rejected ? 8 : 3;
            if (send_order(*updated, reason))
                last_own_orders.insert_or_assign(updated->server_id, *updated);
        }
        return true;
    }
    void publish_own_state() {
        const auto now = Clock::now();
        if (!logged_on || closing || !orders_generation || !positions_generation || now < next_own_poll)
            return;
        next_own_poll = now + std::chrono::milliseconds(50);
        const auto state = config.trading->snapshot();
        if (!trade_reconciled(state.generation)) {
            reject("private generation changed; fresh trading session required", nullptr, true);
            return;
        }
        if (!state.orders_current || !state.position)
            return;
        std::optional<std::vector<DtcOwnFill>> fills;
        bool inspected_fills = false;
        for (const auto& order : state.orders) {
            const auto prior = last_own_orders.find(order.server_id);
            if (prior != last_own_orders.end() && prior->second == order)
                continue;
            unsigned reason = 3;
            if (prior != last_own_orders.end()) {
                if (order.state == OrderState::Working && prior->second.state == OrderState::PendingNew)
                    reason = 2;
                if ((order.state == OrderState::Working || order.state == OrderState::PartFilled) &&
                    prior->second.state == OrderState::PendingReplace)
                    reason = order.native_id != prior->second.native_id ? 7 : order.error.empty() ? 3 : 10;
                if ((order.state == OrderState::Working || order.state == OrderState::PartFilled) &&
                    prior->second.state == OrderState::PendingCancel && !order.error.empty())
                    reason = 9;
                if (order.state == OrderState::Cancelled)
                    reason = 6;
                if (order.state == OrderState::Rejected)
                    reason = 8;
            }
            bool reported_fill = false;
            if (order.fill_baseline_known && order.filled > 0 &&
                (prior == last_own_orders.end() || order.filled > prior->second.filled)) {
                if (!inspected_fills) {
                    fills = config.trading->fills();
                    inspected_fills = true;
                }
                if (fills)
                    for (const auto& fill : *fills)
                        if (fill.server_id == order.server_id && delivered_fills.insert(fill.execution_id).second) {
                            if (!send_order(order, order.state == OrderState::Filled ? 4 : 5, 0, 1, 1, false, &fill))
                                return;
                            reported_fill = true;
                        }
            }
            if (!reported_fill && !send_order(order, reason))
                return;
        }
        last_own_orders.clear();
        for (const auto& order : state.orders)
            last_own_orders.emplace(order.server_id, order);
        if (last_own_position != state.position && send_position(*state.position, 0, true))
            last_own_position = state.position;
    }
    void handle(const DtcFrame& f) {
        if (!negotiated) {
            // Official binary EncodingRequest: int32 version, int32 encoding,
            // char[4] protocol. Never parse this handshake as protobuf.
            const Bytes expected{8, 0, 0, 0, 4, 0, 0, 0, 'D', 'T', 'C', 0};
            if (f.message_type != 6 || f.payload.size() != 12 ||
                !std::equal(expected.begin(), expected.begin() + 4, f.payload.begin()) ||
                !std::equal(expected.begin() + 8, expected.end(), f.payload.begin() + 8)) {
                error = "invalid DTC binary negotiation";
                disconnect();
                return;
            }
            // DTC permits replying with our sole supported encoding even for
            // another request. This bounded endpoint instead closes unsupported
            // encodings explicitly so a JSON/binary-only peer cannot proceed.
            if (!std::equal(expected.begin() + 4, expected.begin() + 8, f.payload.begin() + 4)) {
                error = "unsupported DTC encoding; protobuf required";
                disconnect();
                return;
            }
            if (queue(7, expected))
                negotiated = true;
            return;
        }
        Proto p(f.payload);
        if (!logged_on) {
            if (f.message_type != 1 || p.number(1) != 8) {
                reject("DTC v8 logon required");
                return;
            }
            // Validate text without storing/logging credentials.
            for (auto key : {2U, 3U, 4U, 9U, 10U, 11U})
                (void)p.text(key);
            if (config.require_local_auth) {
                const auto username = p.text(2);
                const auto password = p.text(3);
                const bool username_ok = bounded_constant_time_equal(username, config.local_username);
                const bool password_ok = bounded_constant_time_equal(password, config.local_password);
                if (!username_ok || !password_ok) {
                    reject("DTC local authentication failed");
                    return;
                }
            }
            const auto interval = p.number(7);
            if (interval > 60) {
                reject("heartbeat interval exceeds 60 seconds");
                return;
            }
            heartbeat = std::chrono::seconds(interval ? interval : 10);
            const auto s = source.snapshot();
            Bytes reply;
            integer(reply, 1, 8);
            integer(reply, 2, 1);
            str(reply, 3,
                config.trading                                  ? "MOEX FOL TEST trading"
                : config.source_mode == DtcSourceMode::LiveTest ? "Read-only live TEST; trading disabled"
                                                                : "Read-only replay; trading disabled");
            str(reply, 6, config.source_mode == DtcSourceMode::LiveTest ? "MOEX live TEST DTC" : "MOEX replay DTC");
            for (auto field : {7U, 8U, 9U, 10U, 13U, 17U, 19U})
                integer(reply, field, config.trading && (field == 8 || field == 10));
            // LOGON advertises implemented application capability, not
            // current metadata readiness. Each 506 is gated by fresh source
            // validation so a cold connection can become usable later.
            definitions_capability_advertised = source.capabilities().security_definitions;
            integer(reply, 12, definitions_capability_advertised);
            integer(reply, 14, 1);
            integer(reply, 15, source.capabilities().market_depth);
            integer(reply, 20, source.capabilities().market_data);
            if (queue(2, reply)) {
                logged_on = true;
                pending_wire_logon_capabilities = {
                    .response_fully_written_to_socket = false,
                    .market_depth_updates_best_bid_and_ask = 0,
                    .trading_is_supported = config.trading ? 1U : 0U,
                    .oco_orders_supported = 0,
                    .order_cancel_replace_supported = config.trading ? 1U : 0U,
                    .security_definitions_supported = definitions_capability_advertised ? 1U : 0U,
                    .historical_price_data_supported = 0,
                    .resubscribe_when_market_data_feed_available = 1,
                    .market_depth_is_supported = source.capabilities().market_depth ? 1U : 0U,
                    .one_historical_price_data_request_per_connection = 0,
                    .bracket_orders_supported = 0,
                    .multiple_positions_per_symbol_and_trade_account = 0,
                    .market_data_supported = source.capabilities().market_data ? 1U : 0U};
                pending_logon_response_end = output.size();
                pending_logon_response = true;
                status(s);
            }
            return;
        }
        if (f.message_type == 3)
            return;
        if (f.message_type == 5) {
            disconnect();
            return;
        }
        if (trading_frame(f.message_type, p))
            return;
        if (f.message_type == 506) {
            auto s = source.snapshot();
            const auto& validated = definition_validation(s);
            Bytes reply;
            integer(reply, 1, p.number(1));
            if (!validated.definition || !definitions_capability_advertised ||
                p.text(2) != validated.definition->symbol || p.text(3) != validated.definition->exchange) {
                str(reply, 2, "unknown instrument or metadata unavailable");
                queue(509, reply);
                return;
            }
            const auto& resolved = *validated.definition;
            str(reply, 2, resolved.symbol);
            str(reply, 3, resolved.exchange);
            integer(reply, 4, static_cast<std::uint32_t>(resolved.security_type));
            str(reply, 5, resolved.description);
            real(reply, 6, resolved.min_price_increment);
            real(reply, 8, resolved.currency_value_per_increment);
            // A 507 is the complete final response for this single-instrument
            // server, in both replay and live TEST modes.
            integer(reply, 9, 1);
            if (config.source_mode == DtcSourceMode::Replay) {
                // Preserve the existing replay fixture wire contract. These
                // optional fields are intentionally absent for live TEST
                // until each value has an authoritative source mapping.
                integer(reply, 7, 5);
                real(reply, 10, 1);
                real(reply, 11, 1);
                real(reply, 22, 1);
            }
            integer(reply, 23, source.capabilities().market_depth);
            if (config.source_mode == DtcSourceMode::Replay)
                real(reply, 24, 1);
            str(reply, 28, resolved.currency);
            real(reply, 29, resolved.contract_size);
            integer(reply, 33, static_cast<std::uint64_t>(resolved.security_identifier));
            // Coordinated Connector/Kairos extension, not an official DTC
            // field. A trade-capable client binds every 107 to this session.
            // Preserve the existing depth-only 507 wire contract unchanged.
            if (source.capabilities().market_data)
                integer(reply, 35, static_cast<std::uint64_t>(resolved.session_id));
            if (queue(507, reply)) {
                definition = true;
                accepted_definition = resolved;
                definition_stream_epoch = s.stream_epoch;
                definition_authority_epoch = s.market_data_authority_epoch;
                definition_witness = witness_number(s.session_ready_witness_kind);
                symbol = resolved.symbol;
                exchange = resolved.exchange;
                underlying_board = resolved.underlying_board;
                tick = s.min_step;
                isin = resolved.security_identifier;
            }
            return;
        }
        if (f.message_type == 101) {
            const auto id = p.number(2), action = p.number(1);
            if (action == 2) {
                if (!id || id > UINT32_MAX || (trade_subscribed && id != trade_symbol_id) ||
                    (config.symbol_id && id != config.symbol_id)) {
                    market_data_reject(id <= UINT32_MAX ? static_cast<std::uint32_t>(id) : 0,
                                       "invalid public trade unsubscribe");
                    return;
                }
                if (trade_subscribed)
                    retire_public_deals({}, false);
                return;
            }
            if (action != 1 || !id || id > UINT32_MAX || (config.symbol_id && id != config.symbol_id) ||
                (trade_subscribed && id != trade_symbol_id)) {
                market_data_reject(id <= UINT32_MAX ? static_cast<std::uint32_t>(id) : 0,
                                   "invalid or unsupported public trade subscription");
                return;
            }
            const StatusSnapshot current_status(source);
            const auto& current = current_status.get();
            const auto& validated = definition_validation(current);
            if (!definition || !validated.definition || !definition_matches(current) || current.symbol != symbol ||
                current.underlying_board != underlying_board || current.min_step != tick || current.isin_id != isin ||
                p.text(3) != symbol || p.text(4) != exchange) {
                market_data_reject(static_cast<std::uint32_t>(id), "target or current security definition mismatch");
                return;
            }
            if (!source.capabilities().market_data) {
                market_data_reject(static_cast<std::uint32_t>(id), "source does not publish public trades");
                return;
            }
            // An identical duplicate SUBSCRIBE is idempotent. In particular,
            // it must not move the forward-only cursor past unseen events.
            if (trade_subscribed)
                return;
            plaza2::cgate::Plaza2PublicDealsSnapshot deals;
            try {
                deals = source.public_deals();
            } catch (...) {
                market_data_reject(static_cast<std::uint32_t>(id), "public trade source unavailable");
                return;
            }
            if (!deals.online || !deals.valid || !deals.stream_epoch ||
                (deals.first_sequence && deals.last_sequence && deals.first_sequence > deals.last_sequence)) {
                market_data_reject(static_cast<std::uint32_t>(id),
                                   "public trade source unavailable; retry subscription");
                return;
            }
            // Subscribe from the observed tail. Retained rows are capture
            // history and are never synthesized into DTC trade updates.
            trade_symbol_id = static_cast<std::uint32_t>(id);
            trade_stream_epoch = deals.stream_epoch;
            trade_cursor = deals.last_sequence;
            trade_subscribed = true;
            return;
        }
        if (f.message_type == 102) {
            const auto id = p.number(2), action = p.number(1), levels = p.number(5);
            if (action == 2 && id == symbol_id) {
                depth_subscribed = crossed_snapshot_requested = false;
                return;
            }
            auto s = source.snapshot();
            if (!definition || !source.capabilities().market_depth || !id || id > UINT32_MAX ||
                (action != 1 && action != 3) || p.text(3) != symbol || p.text(4) != exchange ||
                levels > config.max_depth_levels || (config.symbol_id && id != config.symbol_id) ||
                (depth_subscribed && id != symbol_id)) {
                Bytes reply;
                integer(reply, 1, id);
                str(reply, 2, "invalid or unsupported depth subscription");
                queue(121, reply);
                return;
            }
            symbol_id = static_cast<std::uint32_t>(id);
            depth_limit = levels ? static_cast<std::size_t>(levels) : config.max_depth_levels;
            depth_subscribed = action == 1;
            source.configure_depth_limit(depth_limit);
            snapshot(source.snapshot());
            if (!depth_subscribed && crossed_wait)
                crossed_snapshot_requested = true;
            return;
        }
        reject(config.trading ? "unsupported DTC request"
                              : "Read-only DTC: trading, accounts and unsupported requests prohibited");
    }
    void poll() {
        if (listener < 0)
            return;
        if (client < 0) {
            client = ::accept(listener, nullptr, nullptr);
            if (client < 0)
                return;
            if (!nonblocking(client)) {
                error = "cannot configure client socket";
                disconnect();
                return;
            }
#ifdef SO_NOSIGPIPE
            int one = 1;
            setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            last_read = last_write = last_heartbeat = Clock::now();
        }
        auto now = Clock::now();
        const auto idle_timeout =
            config.trading
                ? std::max(config.idle_timeout, std::chrono::duration_cast<std::chrono::milliseconds>(2 * heartbeat))
                : config.idle_timeout;
        const bool idle = now - last_read > idle_timeout;
        if (idle || (!output.empty() && now - last_write > config.write_timeout)) {
            error = "DTC session timeout";
            disconnect();
            return;
        }
        if (!closing) {
            std::array<std::uint8_t, 4096> buffer{};
            // Fixed per-poll I/O budget prevents a flooding peer starving owner.
            const auto n = ::recv(client, buffer.data(), buffer.size(), 0);
            if (n == 0) {
                disconnect();
                return;
            }
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                disconnect();
                return;
            }
            if (n > 0) {
                last_read = now;
                std::vector<DtcFrame> frames;
                if (!decoder.append(std::span(buffer.data(), static_cast<std::size_t>(n)), frames, error)) {
                    if (config.trading && logged_on)
                        reject("invalid DTC frame", nullptr, true);
                    else
                        disconnect();
                    return;
                }
                try {
                    for (const auto& f : frames) {
                        handle(f);
                        if (client < 0 || closing)
                            break;
                    }
                } catch (const std::exception&) {
                    if (client >= 0)
                        reject("invalid DTC request or source failure", nullptr, bool(config.trading));
                }
            }
            if (client < 0)
                return;
            if (logged_on && !closing && (market_resync_pending || trades_resync_pending || crossed_wait))
                poll_market_resync();
            if (logged_on && !closing && depth_subscribed && !market_resync_pending) {
                if (source.incremental_depth()) {
                    publish_depth_commit();
                } else {
                    const auto s = source.status_snapshot();
                    if (withhold_crossed(s)) {
                        // Recovery publishes a fresh snapshot after the uncrossed commit.
                    } else if (!usable(s) || s.symbol != symbol || s.underlying_board != underlying_board ||
                               s.min_step != tick || s.isin_id != isin || !accepted_definition ||
                               (s.full_order_log ? !definition_matches(s)
                                                 : definition_validation(s).definition != accepted_definition) ||
                               s.market_data_authority_epoch != authority_epoch ||
                               witness_number(s.session_ready_witness_kind) != witness) {
                        reject("source authority or metadata changed; fresh session required", &s);
                    } else if (s.source_snapshot_version != version || s.stream_epoch != epoch) {
                        snapshot(s);
                    }
                }
            }
            if (client >= 0 && logged_on && !closing && trade_subscribed && !trades_resync_pending)
                poll_public_deals();
            if (logged_on && !closing && now - last_heartbeat >= heartbeat) {
                queue(3, {});
                last_heartbeat = now;
            }
        }
        if (client < 0)
            return;
        if (!output.empty()) {
            int flags = 0;
#ifdef MSG_NOSIGNAL
            flags = MSG_NOSIGNAL;
#endif
            const auto n = ::send(client, output.data() + sent,
                                  std::min(config.max_write_bytes_per_poll, output.size() - sent), flags);
            if (n > 0) {
                sent += static_cast<std::size_t>(n);
                last_write = now;
                trade_output_ranges.erase(std::remove_if(trade_output_ranges.begin(), trade_output_ranges.end(),
                                                         [&](const auto& range) { return sent >= range.second; }),
                                          trade_output_ranges.end());
                if (pending_logon_response && sent >= pending_logon_response_end) {
                    pending_wire_logon_capabilities.response_fully_written_to_socket = true;
                    last_wire_logon_capabilities = pending_wire_logon_capabilities;
                    pending_wire_logon_capabilities = {};
                    pending_logon_response_end = 0;
                    pending_logon_response = false;
                }
                if (pending_definition_response && sent >= pending_definition_response_end) {
                    ++completed_definition_responses;
                    pending_definition_response_end = 0;
                    pending_definition_response = false;
                }
            } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                disconnect();
                return;
            }
            if (sent == output.size()) {
                output.clear();
                sent = 0;
                trade_output_ranges.clear();
            }
        }
        if (closing && output.empty())
            disconnect();
    }
};

DtcReadOnlyServer::DtcReadOnlyServer(DtcMarketDataSource& s, DtcReadOnlyServerConfig c)
    : impl_(std::make_unique<Impl>(s, std::move(c))) {}
DtcReadOnlyServer::~DtcReadOnlyServer() {
    stop();
}
bool DtcReadOnlyServer::start(std::string& error) {
    error.clear();
    if (impl_->listener >= 0) {
        error = "DTC server already started";
        return false;
    }
    auto fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(impl_->config.port);
    // A restarted writer must be able to reclaim its own loopback listener
    // even if an old authenticated TCP connection is in TIME_WAIT.
    const int reuse_address = 1;
    if (fd < 0 || !nonblocking(fd) ||
        (impl_->config.trading &&
         ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse_address, sizeof(reuse_address)) < 0) ||
        ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 || ::listen(fd, 1) < 0) {
        error = std::string("DTC loopback listen failed: ") + std::strerror(errno);
        close_fd(fd);
        return false;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) < 0) {
        error = "DTC getsockname failed";
        close_fd(fd);
        return false;
    }
    impl_->listener = fd;
    impl_->bound_port = ntohs(addr.sin_port);
    return true;
}
void DtcReadOnlyServer::poll() {
    try {
        impl_->poll();
        impl_->publish_command_result(true);
        impl_->publish_command_result(false);
        impl_->publish_own_state();
        impl_->publish_balance();
    } catch (...) {
        // Covers request handling and subscribed polling/projection alike,
        // including sources that throw a non-std exception. Never propagate
        // source failures into the caller's UI/control-plane owner loop.
        impl_->error = "DTC source failure";
        impl_->disconnect();
    }
}
void DtcReadOnlyServer::stop() noexcept {
    impl_->disconnect();
    close_fd(impl_->listener);
    impl_->bound_port = 0;
}
void DtcReadOnlyServer::resync_market() noexcept {
    impl_->resync_market();
}
void DtcReadOnlyServer::publish_depth_commit() {
    try {
        impl_->publish_depth_commit();
    } catch (...) {
        impl_->error = "DTC committed source failure";
        impl_->disconnect();
    }
}
std::uint64_t DtcReadOnlyServer::last_commit_to_queue_ns() const noexcept {
    return impl_->commit_to_queue_ns;
}
std::uint16_t DtcReadOnlyServer::port() const noexcept {
    return impl_->bound_port;
}
std::uint32_t DtcReadOnlyServer::symbol_id() const noexcept {
    return impl_->symbol_id;
}
bool DtcReadOnlyServer::has_client() const noexcept {
    return impl_->client >= 0;
}
bool DtcReadOnlyServer::has_public_deals_subscription() const noexcept {
    return impl_->trade_subscribed;
}
std::size_t DtcReadOnlyServer::queued_bytes() const noexcept {
    return impl_->output.size() - impl_->sent;
}
const std::string& DtcReadOnlyServer::last_error() const noexcept {
    return impl_->error;
}
const DtcWireLogonCapabilities& DtcReadOnlyServer::last_wire_logon_capabilities() const noexcept {
    return impl_->last_wire_logon_capabilities;
}
std::uint64_t DtcReadOnlyServer::security_definition_responses_fully_written() const noexcept {
    return impl_->completed_definition_responses;
}
} // namespace moex::connector_host::dtc
