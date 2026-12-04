#include "moex/connector_host/dtc_read_only_server.hpp"
#include "moex/plaza2/cgate/plaza2_text.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <fstream>
#include <iostream>
#include <map>
#include <limits>
#include <netinet/in.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace moex::connector_host::dtc;
using Kind = moex::connector_host::dtc::SessionReadyWitnessKind;
using Bytes = std::vector<std::uint8_t>;
void check(bool ok, const char* text) {
    if (!ok) {
        std::cerr << "FAIL: " << text << '\n';
        std::exit(1);
    }
}
void vint(Bytes& b, std::uint64_t v) {
    while (v > 127) {
        b.push_back(static_cast<std::uint8_t>(v) | 128);
        v >>= 7;
    }
    b.push_back(static_cast<std::uint8_t>(v));
}
void num(Bytes& b, unsigned f, std::uint64_t v) {
    vint(b, f * 8);
    vint(b, v);
}
void txt(Bytes& b, unsigned f, const std::string& s) {
    vint(b, f * 8 + 2);
    vint(b, s.size());
    b.insert(b.end(), s.begin(), s.end());
}
void fixed64(Bytes& b, unsigned f, std::uint64_t bits) {
    vint(b, f * 8 + 1);
    for (unsigned i = 0; i < 8; ++i)
        b.push_back(static_cast<std::uint8_t>(bits >> (i * 8)));
}
void dbl(Bytes& b, unsigned f, double value) {
    fixed64(b, f, std::bit_cast<std::uint64_t>(value));
}
Bytes packet(unsigned type, Bytes p) {
    const auto n = p.size() + 4;
    Bytes b{static_cast<std::uint8_t>(n), static_cast<std::uint8_t>(n >> 8), static_cast<std::uint8_t>(type),
            static_cast<std::uint8_t>(type >> 8)};
    b.insert(b.end(), p.begin(), p.end());
    return b;
}
// Independent test reader: verifies outgoing protobuf wire types and decodes
// floats/text, rather than consulting any production serialization helper.
struct Read {
    std::map<unsigned, std::uint64_t> n;
    std::map<unsigned, std::string> s;
    std::map<unsigned, float> f;
    std::map<unsigned, double> d;
    explicit Read(const Bytes& b) {
        std::size_t pos = 0;
        auto var = [&]() {
            std::uint64_t result = 0;
            unsigned shift = 0;
            for (;;) {
                check(pos < b.size() && shift < 70, "outgoing varint bounds");
                auto c = b[pos++];
                result |= std::uint64_t(c & 127) << shift;
                if (c < 128)
                    return result;
                shift += 7;
            }
        };
        while (pos < b.size()) {
            const auto tag = var();
            auto key = static_cast<unsigned>(tag >> 3);
            switch (tag & 7) {
            case 0:
                n[key] = var();
                break;
            case 1: {
                check(pos + 8 <= b.size(), "outgoing double bounds");
                std::uint64_t bits = 0;
                for (unsigned i = 0; i < 8; ++i)
                    bits |= std::uint64_t(b[pos++]) << (i * 8);
                d[key] = std::bit_cast<double>(bits);
                break;
            }
            case 2: {
                auto len = var();
                check(len <= b.size() - pos, "outgoing string bounds");
                s[key] = std::string(b.begin() + static_cast<std::ptrdiff_t>(pos),
                                     b.begin() + static_cast<std::ptrdiff_t>(pos + len));
                check(moex::plaza2::cgate::text::valid_utf8(s[key]), "all protobuf strings are UTF-8");
                pos += len;
                break;
            }
            case 5: {
                check(pos + 4 <= b.size(), "outgoing float bounds");
                std::uint32_t bits = 0;
                for (unsigned i = 0; i < 4; ++i)
                    bits |= std::uint32_t(b[pos++]) << (i * 8);
                f[key] = std::bit_cast<float>(bits);
                break;
            }
            default:
                check(false, "unexpected outgoing wire type");
            }
        }
    }
};
std::uint64_t number_or_zero(const Read& message, unsigned field) {
    const auto found = message.n.find(field);
    return found == message.n.end() ? 0 : found->second;
}
struct Replay : DtcMarketDataSource {
    DtcMarketDataSnapshot state;
    bool security_definitions{true};
    bool incremental{false};
    std::vector<DtcMarketDataLevel> changes;
    bool optimistic_capabilities{false};
    unsigned failure_mode{0};
    bool borrow_status{false};
    mutable unsigned full_snapshot_calls{}, status_copy_calls{}, status_borrow_calls{};
    Replay() {
        state.symbol = "ALRS-12.26";
        state.underlying_board = "RFUD";
        state.min_step = "0.01";
        state.isin_id = 123;
        state.transport_active = state.source_online = state.aggr_online = state.snapshot_complete = true;
        state.book_snapshot_current = state.market_data_display_allowed = state.refdata_metadata_current = true;
        state.session_ready_witness_kind = Kind::LateJoinCorroboratedSnapshot;
        state.source_consistent = false;
        state.target_authoritative = false; // intentional provisional fixture
        state.order_entry_allowed = true;   // malicious/optimistic upstream cannot turn on execution
        state.stream_epoch = 73;
        state.source_snapshot_version = 9;
        state.market_data_authority_epoch = 2;
        state.snapshot_watermark = 55;
        state.source_snapshot_hash = 1234;
        state.levels = {
            {.price_scaled = -100000,
             .volume = 5,
             .side = DtcDepthSide::Bid,
             .source_row_id = 9001,
             .source_sequence = 54},
            {.price_scaled = 0, .volume = 7, .side = DtcDepthSide::Ask, .source_row_id = 9002, .source_sequence = 55}};
    }
    DtcMarketDataSnapshot snapshot() const override {
        ++full_snapshot_calls;
        if (failure_mode == 1)
            throw std::runtime_error("synthetic source failure");
        if (failure_mode == 2)
            throw 42;
        return state;
    }
    bool incremental_depth() const noexcept override {
        return incremental;
    }
    std::span<const DtcMarketDataLevel> depth_changes() const noexcept override {
        return changes;
    }
    DtcMarketDataSnapshot status_snapshot() const override {
        ++status_copy_calls;
        auto out = snapshot();
        if (incremental)
            out.levels.clear();
        return out;
    }
    const DtcMarketDataSnapshot* status_snapshot_view() const override {
        ++status_borrow_calls;
        return borrow_status ? &state : nullptr;
    }
    DtcReadOnlyCapabilities capabilities() const noexcept override {
        return {.market_data = false,
                .market_depth = true,
                .security_definitions = security_definitions,
                .accounts = optimistic_capabilities,
                .positions = optimistic_capabilities,
                .orders = optimistic_capabilities,
                .order_entry = optimistic_capabilities};
    }
};
std::string description() {
    return moex::plaza2::cgate::text::spectra_fixed_string_to_utf8(
        "\xd4\xfc\xfe\xf7\xe5\xf0\xf1\xed\xfb\xe9 \xea\xee\xed\xf2\xf0\xe0\xea\xf2 ALRS-12.26");
}
DtcReadOnlyServerConfig config() {
    DtcReadOnlyServerConfig c;
    c.currency = "RUB";
    c.contract_size = 100;
    c.currency_value_per_increment = 1; // explicitly declared fake replay economics, RUB/tick/contract
    c.description = description();
    return c;
}
void mark_live_refdata_proven(Replay& source) {
    auto& state = source.state;
    state.session_id = 321;
    state.refdata_vcb_join_current = true;
    state.future_vcb_provenance_present = true;
    state.refdata_board_proven = true;
    state.refdata_currency_proven = true;
    state.target_is_future = true;
    state.future_vcb_base_contract_code = "ALRS";
    state.future_vcb_base_contract_id = 42;
    state.definition_source_provenance = {.stream_code = moex::plaza2::generated::StreamCode::kFortsRefdataRepl,
                                          .table_code =
                                              moex::plaza2::generated::TableCode::kFortsRefdataReplFutInstruments,
                                          .repl_rev = 73,
                                          .lifenum = 12,
                                          .present = true};
    state.future_instruments_provenance = {.stream_code = moex::plaza2::generated::StreamCode::kFortsRefdataRepl,
                                           .table_code =
                                               moex::plaza2::generated::TableCode::kFortsRefdataReplFutInstruments,
                                           .repl_rev = 73,
                                           .lifenum = 12,
                                           .present = true};
    state.future_sess_contents_provenance = {.stream_code = moex::plaza2::generated::StreamCode::kFortsRefdataRepl,
                                             .table_code =
                                                 moex::plaza2::generated::TableCode::kFortsRefdataReplFutSessContents,
                                             .repl_rev = 74,
                                             .lifenum = 12,
                                             .present = true};
    state.session_provenance = {.stream_code = moex::plaza2::generated::StreamCode::kFortsRefdataRepl,
                                .table_code = moex::plaza2::generated::TableCode::kFortsRefdataReplSession,
                                .repl_rev = 76,
                                .lifenum = 12,
                                .present = true};
    state.future_vcb_provenance = {.stream_code = moex::plaza2::generated::StreamCode::kFortsRefdataRepl,
                                   .table_code = moex::plaza2::generated::TableCode::kFortsRefdataReplFutVcb,
                                   .repl_rev = 77,
                                   .lifenum = 12,
                                   .present = true};
    state.future_vcb_repl_rev = 77;
    state.future_vcb_lifenum = 12;
    state.description = "Authoritative TEST future";
    state.currency = "RUB";
    state.contract_size = "10";
    state.currency_value_per_increment = "2.5";
}
struct Harness {
    Replay source;
    DtcSourceMode source_mode{DtcSourceMode::Replay};
    DtcReadOnlyServer server;
    int fd{-1};
    DtcFrameDecoder decoder;
    std::vector<DtcFrame> got;
    bool eof{};
    explicit Harness(DtcReadOnlyServerConfig c = config()) : source_mode(c.source_mode), server(source, std::move(c)) {
        std::string error;
        check(server.start(error), error.c_str());
        connect();
    }
    ~Harness() {
        if (fd >= 0)
            ::close(fd);
    }
    void connect() {
        if (fd >= 0)
            ::close(fd);
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        check(fd >= 0, "client socket");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(server.port());
        check(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "loopback connect");
        check(fcntl(fd, F_SETFL, O_NONBLOCK) == 0, "client nonblocking");
        decoder.reset();
        got.clear();
        eof = false;
        server.poll();
    }
    void send(const Bytes& b) {
        check(::send(fd, b.data(), b.size(), 0) == static_cast<ssize_t>(b.size()), "client send");
    }
    void pump(unsigned iterations = 50) {
        for (unsigned i = 0; i < iterations; ++i) {
            server.poll();
            std::array<std::uint8_t, 8192> b{};
            auto n = ::recv(fd, b.data(), b.size(), 0);
            if (n > 0) {
                std::string error;
                check(decoder.append(std::span(b.data(), static_cast<std::size_t>(n)), got, error), error.c_str());
            } else if (n == 0)
                eof = true;
            else
                check(errno == EAGAIN || errno == EWOULDBLOCK, "client recv");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    std::size_t count(unsigned type) const {
        std::size_t result = 0;
        for (const auto& f : got)
            if (f.message_type == type)
                ++result;
        return result;
    }
    const DtcFrame& first(unsigned type) const {
        for (const auto& f : got)
            if (f.message_type == type)
                return f;
        std::string received_types;
        for (const auto& f : got) {
            if (!received_types.empty())
                received_types += ",";
            received_types += std::to_string(f.message_type);
        }
        const auto message =
            "expected response type " + std::to_string(type) + " missing; received types [" + received_types + "]";
        check(false, message.c_str());
        return got.front();
    }
    void logon(bool expect_security_definitions = true, std::string_view username = {}, std::string_view password = {},
               bool expect_success = true, bool expect_trading = false) {
        // Literal official binary negotiation, deliberately fragmented.
        const Bytes handshake{16, 0, 6, 0, 8, 0, 0, 0, 4, 0, 0, 0, 'D', 'T', 'C', 0};
        send(Bytes(handshake.begin(), handshake.begin() + 3));
        pump(2);
        check(got.empty(), "fragment produced response");
        send(Bytes(handshake.begin() + 3, handshake.end()));
        pump(5);
        check(first(7).payload == Bytes(handshake.begin() + 4, handshake.end()), "binary encoding response");
        Bytes p;
        num(p, 1, 8);
        num(p, 7, 10);
        if (!username.empty() || !password.empty()) {
            txt(p, 2, std::string(username));
            txt(p, 3, std::string(password));
        }
        txt(p, 11, "Kairos-test");
        send(packet(1, p));
        if (!expect_success) {
            pump(5);
            return;
        }
        // Keep this loopback protocol test robust when the CI host schedules
        // the client/server less promptly than the 5 ms fixture pump window.
        for (unsigned i = 0; i < 100 && count(2) == 0 && !eof; ++i)
            pump(1);
        Read reply(first(2).payload);
        check(reply.n[1] == 8 && reply.n[2] == 1 && reply.n[12] == (expect_security_definitions ? 1 : 0) &&
                  reply.n[15] == 1,
              "v8 read-only capability logon");
        for (unsigned f : {8U, 9U, 10U, 17U, 19U, 20U})
            check(reply.n[f] == (expect_trading && (f == 8 || f == 10)), "explicit trading capabilities");
        if (source_mode == DtcSourceMode::LiveTest && !expect_trading)
            check(reply.s[3] == "Read-only live TEST; trading disabled" && reply.s[6] == "MOEX live TEST DTC",
                  "live TEST logon identity is not replay text");
    }
    Bytes definition_request() {
        Bytes p;
        num(p, 1, 41);
        txt(p, 2, source.state.symbol);
        txt(p, 3, std::string(kDtcMoexSpectraExchange));
        return packet(506, p);
    }
    Bytes depth(unsigned action = 1, unsigned id = 0, unsigned levels = 20) {
        if (id == 0)
            id = server.symbol_id() == 0 ? 7 : server.symbol_id();
        Bytes p;
        num(p, 1, action);
        num(p, 2, id);
        txt(p, 3, source.state.symbol);
        txt(p, 4, std::string(kDtcMoexSpectraExchange));
        num(p, 5, levels);
        return packet(102, p);
    }
    void subscribe() {
        // Coalesced final-definition and subscription requests must retain order.
        auto b = definition_request();
        auto d = depth();
        b.insert(b.end(), d.begin(), d.end());
        send(b);
        pump();
    }
};

void replay_roundtrip() {
    Harness h;
    const auto capabilities = h.source.capabilities();
    check(!capabilities.accounts && !capabilities.positions && !capabilities.orders && !capabilities.order_entry,
          "normal replay fixture keeps account and order capabilities false");
    h.logon();
    h.subscribe();
    check(h.count(145) == 2, "provisional late join emits complete signed/zero depth");
    Read def(h.first(507).payload);
    check(def.n[1] == 41 && def.n[4] == 1 && def.n[9] == 1 && def.n[33] == 123,
          "future security type and final definition identity are independent of symbol ID");
    check(def.s[5] == "Фьючерсный контракт ALRS-12.26", "exact CP1251 to UTF-8 protobuf roundtrip");
    check(def.s[28] == "RUB" && def.f[29] == 100 && def.f[8] == 1,
          "explicit definition metadata and float tag8 tick value");
    std::size_t final_def = 0, feed = 0, symbol = 0, authority = 0, depth = 0;
    for (std::size_t i = 0; i < h.got.size(); ++i) {
        const auto type = h.got[i].message_type;
        if (type == 507)
            final_def = i;
        if (type == 100)
            feed = i;
        if (type == 116)
            symbol = i;
        if (type == 700)
            authority = i;
        if (type == 145 && !depth)
            depth = i;
    }
    check(final_def < feed && feed < symbol && symbol < authority && authority < depth,
          "definition/feed/symbol/authority/depth ordering");
    Read a(h.first(700).payload);
    check(a.n[2] == 0, "authority is nonpopup");
    check(a.s[1] == "moex.source_authority.v1 "
                    "{\"symbol_id\":7,\"source_mode\":\"replay\",\"stream_epoch\":73,\"aggr_online\":true,"
                    "\"book_snapshot_current\":true,"
                    "\"session_ready_witness_kind\":\"LateJoinCorroboratedSnapshot\",\"market_data_display_allowed\":"
                    "true,\"order_entry_allowed\":false,\"exchange_confirmed\":false}",
          "exact agreed authority JSON envelope");
    unsigned row = 0;
    for (const auto& f : h.got)
        if (f.message_type == 145) {
            Read d(f.payload);
            check(d.n[11] == 73 && d.n[12] == 1 && d.n[13] == 9 && d.n[15] == 2,
                  "batch source metadata matches authority epoch");
            check(d.n[20] == 9001 + row && d.n[19] == 54 + row, "CGate row identity/revision preserved");
            check(d.f[2] == (row == 0 ? -1.0F : 0.0F), "zero and negative prices preserved");
            check(d.n[5] == 1 && d.n[7] == (row == 0 ? 3 : 1), "positional begin/final markers");
            ++row;
        }
    h.got.clear();
    ++h.source.state.source_snapshot_version;
    h.source.state.levels[0].volume = 9;
    h.pump();
    check(h.count(145) == 2, "updated replay version emits replacement snapshot");
    check(Read(h.first(145).payload).n[12] == 2, "server batch sequence increments");
    h.got.clear();
    h.send(h.depth(2));
    h.pump();
    ++h.source.state.source_snapshot_version;
    h.pump();
    check(h.count(145) == 0, "unsubscribe stops snapshots");
    h.send(h.depth(3));
    h.pump();
    check(h.count(145) == 2, "one shot snapshot request");
    h.got.clear();
    ++h.source.state.source_snapshot_version;
    h.pump();
    check(h.count(145) == 0, "one shot does not subscribe");
}
void live_test_metadata_and_auth() {
    auto c = config();
    c.source_mode = DtcSourceMode::LiveTest;
    c.symbol_id = 17;
    // Deliberately conflicting replay terms must be ignored by live_test.
    c.currency = "REPLAY-CURRENCY";
    c.description = "replay description must not leak";
    c.contract_size = 999;
    c.currency_value_per_increment = 999;
    Harness h(c);
    mark_live_refdata_proven(h.source);
    const auto mapped = validate_dtc_security_definition(h.source.state, DtcSourceMode::LiveTest);
    check(mapped.available() && mapped.definition->exchange == kDtcMoexSpectraExchange &&
              mapped.definition->underlying_board == "RFUD" && mapped.definition->currency == "RUB" &&
              mapped.definition->contract_size == 10 && mapped.definition->future_vcb_provenance.lifenum == 12,
          "canonical definition keeps DTC venue separate from raw board and includes source terms/provenance");
    const auto initial_definition_version = mapped.definition->definition_version;
    auto book_only_change = h.source.state;
    ++book_only_change.source_snapshot_version;
    book_only_change.source_snapshot_hash ^= 0x100;
    const auto same_definition = validate_dtc_security_definition(book_only_change, DtcSourceMode::LiveTest);
    check(same_definition.available() && same_definition.definition->definition_version == initial_definition_version,
          "canonical definition version is independent of AGGR book-only changes");
    auto changed_session_source = h.source.state;
    ++changed_session_source.session_provenance.repl_rev;
    const auto changed_session_definition =
        validate_dtc_security_definition(changed_session_source, DtcSourceMode::LiveTest);
    check(changed_session_definition.available() &&
              changed_session_definition.definition->definition_version != initial_definition_version,
          "canonical definition version includes active-session source provenance");
    auto wrong_generation = h.source.state;
    wrong_generation.definition_source_provenance.lifenum = 13;
    const auto wrong_generation_result = validate_dtc_security_definition(wrong_generation, DtcSourceMode::LiveTest);
    check(!wrong_generation_result.available() &&
              wrong_generation_result.reason ==
                  "current futures terms lack matching-generation source-table provenance",
          "canonical definition rejects cross-generation REFDATA provenance with a specific reason");
    auto inconsistent_generation = h.source.state;
    inconsistent_generation.future_instruments_provenance.lifenum = 13;
    const auto inconsistent_generation_result =
        validate_dtc_security_definition(inconsistent_generation, DtcSourceMode::LiveTest);
    check(!inconsistent_generation_result.available() &&
              inconsistent_generation_result.reason ==
                  "additional current futures-table provenance is from another REFDATA generation",
          "canonical definition rejects an additional source table from another REFDATA generation");
    auto inconsistent_session_generation = h.source.state;
    inconsistent_session_generation.session_provenance.lifenum = 13;
    const auto inconsistent_session_result =
        validate_dtc_security_definition(inconsistent_session_generation, DtcSourceMode::LiveTest);
    check(!inconsistent_session_result.available() &&
              inconsistent_session_result.reason ==
                  "active session REFDATA source generation/provenance is missing or inconsistent",
          "canonical definition rejects active-session provenance from another REFDATA generation");
    auto missing_session_source = h.source.state;
    missing_session_source.session_provenance.present = false;
    const auto missing_session_result =
        validate_dtc_security_definition(missing_session_source, DtcSourceMode::LiveTest);
    check(!missing_session_result.available() &&
              missing_session_result.reason ==
                  "active session REFDATA source generation/provenance is missing or inconsistent",
          "canonical definition requires committed active-session source provenance");
    auto spread = h.source.state;
    spread.target_is_spread = true;
    check(!validate_dtc_security_definition(spread, DtcSourceMode::LiveTest).available(),
          "calendar spread is not mapped to the outright futures DTC profile");
    check(!h.server.last_wire_logon_capabilities().response_fully_written_to_socket,
          "wire logon capabilities remain unobserved before a LOGON_RESPONSE is fully written");
    h.logon();
    const auto logon_reply = Read(h.first(2).payload);
    const auto& observed_wire_capabilities = h.server.last_wire_logon_capabilities();
    check(observed_wire_capabilities.response_fully_written_to_socket &&
              observed_wire_capabilities.market_depth_updates_best_bid_and_ask == number_or_zero(logon_reply, 7) &&
              observed_wire_capabilities.trading_is_supported == number_or_zero(logon_reply, 8) &&
              observed_wire_capabilities.oco_orders_supported == number_or_zero(logon_reply, 9) &&
              observed_wire_capabilities.order_cancel_replace_supported == number_or_zero(logon_reply, 10) &&
              observed_wire_capabilities.security_definitions_supported == number_or_zero(logon_reply, 12) &&
              observed_wire_capabilities.historical_price_data_supported == number_or_zero(logon_reply, 13) &&
              observed_wire_capabilities.resubscribe_when_market_data_feed_available ==
                  number_or_zero(logon_reply, 14) &&
              observed_wire_capabilities.market_depth_is_supported == number_or_zero(logon_reply, 15) &&
              observed_wire_capabilities.one_historical_price_data_request_per_connection ==
                  number_or_zero(logon_reply, 16) &&
              observed_wire_capabilities.bracket_orders_supported == number_or_zero(logon_reply, 17) &&
              observed_wire_capabilities.multiple_positions_per_symbol_and_trade_account ==
                  number_or_zero(logon_reply, 19) &&
              observed_wire_capabilities.market_data_supported == number_or_zero(logon_reply, 20),
          "receipt wire-capability snapshot exactly matches the independent LOGON_RESPONSE decoder");
    h.subscribe();
    Read definition(h.first(507).payload);
    check(definition.n[4] == 1 && definition.n[9] == 1 && definition.n[33] == 123,
          "live TEST definition uses FUTURE/final fields and source ISIN, not DTC symbol ID");
    check(definition.s[3] == kDtcMoexSpectraExchange,
          "DTC Exchange is the gateway venue identifier, not the source ASTS SECBOARD board");
    check(definition.s[5] == "Authoritative TEST future" && definition.s[28] == "RUB" && definition.f[6] == 0.01F &&
              definition.f[29] == 10 && definition.f[8] == 2.5F,
          "live TEST 507 uses source metadata, not replay economics");
    for (const auto field : {7U, 10U, 11U, 22U, 24U})
        check(!definition.n.contains(field) && !definition.f.contains(field),
              "live TEST 507 omits unmapped optional economics");
    check(Read(h.first(145).payload).n[1] == 17, "live TEST depth uses fixed DTC symbol identity");
    const auto authority = Read(h.first(700).payload).s[1];
    check(authority.find("\"source_mode\":\"live_test\"") != std::string::npos &&
              authority.find("\"symbol_id\":17") != std::string::npos,
          "live TEST authority is explicitly identified");
    auto unsupported = c;
    Harness unsupported_currency(unsupported);
    mark_live_refdata_proven(unsupported_currency.source);
    unsupported_currency.source.state.description = "Authoritative TEST future";
    unsupported_currency.source.state.currency = "USD";
    unsupported_currency.source.state.refdata_currency_proven = false;
    unsupported_currency.source.state.contract_size = "10";
    unsupported_currency.source.state.currency_value_per_increment = "2.5";
    unsupported_currency.logon();
    unsupported_currency.subscribe();
    check(unsupported_currency.count(509) == 1 && unsupported_currency.count(507) == 0,
          "live TEST unsupported quotation currency fails 507 closed");
    h.got.clear();
    h.source.state.refdata_vcb_join_current = false;
    h.pump();
    check(h.count(700) == 1 && h.count(145) == 0 && h.count(5) == 1 && h.eof,
          "live TEST fut_vcb revocation fences depth and closes the session");

    auto missing = c;
    Harness invalid(missing);
    mark_live_refdata_proven(invalid.source);
    invalid.source.state.description.clear();
    invalid.source.state.currency.clear();
    invalid.source.state.contract_size.clear();
    invalid.source.state.currency_value_per_increment.clear();
    invalid.logon();
    invalid.subscribe();
    check(invalid.count(509) == 1 && invalid.count(507) == 0 && invalid.count(145) == 0,
          "live TEST missing authoritative 507 metadata fails closed");

    Harness ambiguous(c);
    mark_live_refdata_proven(ambiguous.source);
    ambiguous.source.state.refdata_vcb_join_ambiguous = true;
    ambiguous.source.state.description = "Authoritative TEST future";
    ambiguous.source.state.currency = "RUB";
    ambiguous.source.state.contract_size = "10";
    ambiguous.source.state.currency_value_per_increment = "2.5";
    ambiguous.logon();
    ambiguous.subscribe();
    check(ambiguous.count(509) == 1 && ambiguous.count(507) == 0, "live TEST ambiguous fut_vcb join fails 507 closed");

    auto auth = c;
    auth.require_local_auth = true;
    auth.local_username = "local-user";
    auth.local_password = "local-password";
    Harness wrong(auth);
    mark_live_refdata_proven(wrong.source);
    wrong.logon(false, "wrong-user", "wrong-password", false);
    wrong.pump(3);
    check(wrong.count(5) == 1 && wrong.eof, "dedicated local DTC credentials fence invalid logon");
    Harness correct(auth);
    mark_live_refdata_proven(correct.source);
    correct.source.state.description = "Authoritative TEST future";
    correct.source.state.currency = "RUB";
    correct.source.state.contract_size = "10";
    correct.source.state.currency_value_per_increment = "2.5";
    correct.logon(true, "local-user", "local-password");
    check(correct.count(2) == 1, "dedicated local DTC credentials permit valid logon");
}
void complete_fol_identity(Replay& source);
void manual_trading_reconnect(bool deferred) {
    using moex::connector_host::OrderState;
    using moex::plaza2_trade::Plaza2TradeSide;
    auto c = config();
    c.idle_timeout = std::chrono::milliseconds(30);
    c.write_timeout = std::chrono::milliseconds(150);
    c.max_queued_bytes = 8192;
    c.source_mode = DtcSourceMode::LiveTest;
    c.require_local_auth = true;
    c.local_username = "kairos";
    c.local_password = "private-fixture";
    DtcTradingSnapshot snapshot{.position = 0, .orders_current = true, .fills_current = true};
    unsigned submitted{}, moved{}, cancelled{}, lost{}, reconciled{};
    std::vector<DtcOwnFill> fills;
    std::optional<DtcOwnBalance> balance;
    c.trading = DtcTradingHooks{
        .account = "FAKE001",
        .snapshot = [&] { return snapshot; },
        .fills = [&] { return std::optional{fills}; },
        .balance = [&] { return balance; },
        .place =
            [&](std::string id, Plaza2TradeSide side, bool ioc, std::string price, std::int32_t qty, bool automated) {
                if (std::any_of(snapshot.orders.begin(), snapshot.orders.end(),
                                [&](const auto& order) { return order.client_id == id; }))
                    return std::string("duplicate ClientOrderID");
                ++submitted;
                snapshot.orders.push_back({.client_id = std::move(id),
                                           .server_id = automated ? "9022" : "9021",
                                           .native_id = automated ? "1833" : "1832",
                                           .price = std::move(price),
                                           .state = OrderState::PendingNew,
                                           .side = side,
                                           .ioc = ioc,
                                           .quantity = qty,
                                           .remaining = qty,
                                           .fill_baseline_known = true,
                                           .dtc_owned = true,
                                           .automated = automated});
                return std::string{};
            },
        .move =
            [&](std::string_view key, std::string price, std::int32_t qty) {
                check(key == "9021" && price == "123.46000" && qty == 2, "DTC preserves total on price-only Move");
                ++moved;
                snapshot.orders.front().state = OrderState::PendingReplace;
                return std::string{};
            },
        .cancel =
            [&](std::string_view key) {
                check(key == "9021" || key == "9022", "DTC cancellation uses stable server identity");
                ++cancelled;
                return std::string{};
            },
        .disconnected = [&] { ++lost; },
        .reconciled = [&] { ++reconciled; }};
    std::array<std::optional<DtcTradeCommand>, 2> deferred_commands;
    bool hold_add = false;
    if (deferred) {
        auto place = std::move(c.trading->place);
        auto move = std::move(c.trading->move);
        auto cancel = std::move(c.trading->cancel);
        c.trading->submit = [&](DtcTradeCommand command) {
            auto& pending = deferred_commands[command.kind == DtcTradeCommand::Kind::Cancel];
            if (pending)
                return false;
            pending = std::move(command);
            return true;
        };
        c.trading->take_result = [&, place = std::move(place), move = std::move(move),
                                  cancel = std::move(cancel)](bool cancellation) -> std::optional<std::string> {
            if (!cancellation && hold_add)
                return std::nullopt;
            auto command = std::exchange(deferred_commands[cancellation], std::nullopt);
            if (!command)
                return std::nullopt;
            if (command->client_id == "stalled-add")
                return "simulated persistence timeout";
            switch (command->kind) {
            case DtcTradeCommand::Kind::Add:
                return place(std::move(command->client_id), command->side, command->ioc, std::move(command->price),
                             command->quantity, command->automated);
            case DtcTradeCommand::Kind::Move:
                return move(command->server_id, std::move(command->price), command->quantity);
            case DtcTradeCommand::Kind::Cancel:
                return cancel(command->server_id);
            }
            return "unexpected DTC command";
        };
    }
    Harness h(std::move(c));
    mark_live_refdata_proven(h.source);
    const auto await = [&](const auto& ready) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (!ready() && !h.eof && std::chrono::steady_clock::now() < deadline)
            h.pump(1);
    };
    const auto logon = [&] {
        h.logon(true, "kairos", "private-fixture", true, true);
        h.send(h.definition_request());
        await([&] { return h.count(507) != 0; });
        check(h.count(507) == 1, "authenticated endpoint resolves current security definition");
        h.got.clear();
    };
    const auto query = [&](unsigned type, unsigned id) {
        Bytes request;
        num(request, 1, id);
        h.send(packet(type, request));
        h.pump(15);
    };
    const auto add = [&](unsigned automated, std::string id = "abc-123") {
        Bytes request;
        txt(request, 1, h.source.state.symbol);
        txt(request, 2, std::string(kDtcMoexSpectraExchange));
        txt(request, 3, "FAKE001");
        txt(request, 4, std::move(id));
        num(request, 5, 2);
        num(request, 6, 1);
        dbl(request, 7, 123.45);
        dbl(request, 9, 2);
        num(request, 10, 1);
        num(request, 12, automated);
        h.send(packet(208, request));
        h.pump(15);
    };
    logon();
    add(false);
    check(submitted == 0 && Read(h.first(301).payload).n[11] == 8, "submit waits for fresh private snapshots");
    h.got.clear();
    query(400, 71);
    check(Read(h.first(401).payload).s[3] == "FAKE001", "authenticated account discovery");
    query(601, 75);
    check(Read(h.first(602).payload).n[1] == 75 && h.count(600) == 0,
          "unavailable PART balance is rejected without publishing zero");
    h.got.clear();
    balance = DtcOwnBalance{.free_kopecks = 4321, .blocked_kopecks = 5679, .total_kopecks = 10000};
    query(601, 76);
    const auto cash_reply = [&] {
        return std::ranges::find_if(h.got, [](const DtcFrame& frame) {
            return frame.message_type == 600 && number_or_zero(Read(frame.payload), 1) == 76;
        });
    };
    await([&] { return cash_reply() != h.got.end(); });
    const auto cash_frame = cash_reply();
    check(cash_frame != h.got.end(), "balance request 76 gets a scoped reply");
    const Read cash(cash_frame->payload);
    check(cash.n.at(1) == 76 && cash.d.at(2) == 100 && cash.d.at(3) == 43.21 && cash.d.at(7) == 56.79 &&
              cash.s.at(4) == "RUB" && cash.s.at(5) == "FAKE001" && cash.n.at(8) == 1 && cash.n.at(9) == 1 &&
              !cash.d.contains(6) && !cash.d.contains(12) && !cash.d.contains(13),
          "PART cash/free/blocked amounts map without equity or P/L synthesis");
    h.got.clear();
    balance = DtcOwnBalance{};
    h.pump(280);
    const Read zero(h.first(600).payload);
    check(zero.n.at(11) == 1 && zero.d.at(2) == 0 && !zero.n.contains(10),
          "a fresh zero balance is sent as an unsolicited real balance");
    h.got.clear();
    balance.reset();
    Bytes wrong_balance;
    num(wrong_balance, 1, 77);
    txt(wrong_balance, 2, "FAKE002");
    h.send(packet(601, wrong_balance));
    h.pump(15);
    check(Read(h.first(602).payload).s.at(2) == "invalid trade account", "unrelated account cannot request balance");
    query(300, 72);
    check(Read(h.first(301).payload).n[28] == 1, "verified empty order snapshot");
    query(305, 73);
    check(Read(h.first(306).payload).n[10] == 1 && reconciled == 1, "empty position arms authenticated endpoint");
    query(303, 74);
    check(Read(h.first(308).payload).n.at(1) == 74, "historical fills requires an explicit range");
    h.got.clear();
    Bytes dated_fills;
    num(dated_fills, 1, 78);
    num(dated_fills, 3, 1);
    fixed64(dated_fills, 5, 1800000000);
    h.send(packet(303, dated_fills));
    h.pump(15);
    check(Read(h.first(308).payload).n.at(1) == 78 && !h.eof && h.count(5) == 0,
          "unsupported fixed64 fill date receives a scoped reject without disconnecting");
    Bytes current_fills;
    num(current_fills, 1, 79);
    num(current_fills, 3, 1);
    h.send(packet(303, current_fills));
    h.pump(15);
    check(Read(h.first(304).payload).n[14] == 1, "verified empty current fill history");
    snapshot.position = 1;
    h.got.clear();
    h.pump(80);
    check(Read(h.first(306).payload).d.at(6) == 1, "unsolicited position reflects committed exposure");
    snapshot.position = 0;
    h.got.clear();
    h.pump(80);
    const Read flattened(h.first(306).payload);
    check(flattened.n.at(11) == 1 && flattened.n.at(10) == 0 && flattened.d.at(6) == 0,
          "unsolicited flat update clears the symbol without NoPositions");
    h.got.clear();
    add(2);
    check(submitted == 0 && Read(h.first(301).payload).n[11] == 8, "non-boolean automation flag refused");
    h.got.clear();
    add(false);
    check(submitted == 1 && Read(h.first(301).payload).n[10] == 2, "submission ack remains pending");
    snapshot.orders.front().state = OrderState::PartFilled;
    snapshot.orders.front().filled = 1;
    snapshot.orders.front().remaining = 1;
    fills.push_back({.server_id = "9021",
                     .native_id = "1832",
                     .execution_id = "321:77:1",
                     .price = "123.45",
                     .timestamp_seconds = 1800000000,
                     .quantity = 1,
                     .exchange_time_ns = 1'800'000'000'123'000'000,
                     .side = Plaza2TradeSide::Buy});
    h.got.clear();
    h.pump(80);
    auto fill = Read(h.first(301).payload);
    check(fill.n[11] == 5 && fill.d[19] == 1 && fill.d[24] == 1 && fill.s[25] == "321:77:1" &&
              std::bit_cast<std::uint64_t>(fill.d.at(23)) == 1'800'000'000'123,
          "committed partial fill carries stable execution identity and milliseconds");
    h.got.clear();
    Bytes history;
    num(history, 1, 80);
    num(history, 3, 1);
    h.send(packet(303, history));
    h.pump(15);
    check(std::bit_cast<std::uint64_t>(Read(h.first(304).payload).d.at(9)) == 1'800'000'000,
          "historical fill retains the protocol's seconds unit");
    h.got.clear();
    Bytes replace;
    txt(replace, 1, "9021");
    txt(replace, 2, "abc-123");
    dbl(replace, 3, 123.46);
    h.send(packet(204, replace));
    h.pump(15);
    check(moved == 0 && Read(h.first(301).payload).n.at(11) == 10,
          "present replacement price without Price1IsSet is rejected");
    h.got.clear();
    Bytes no_change;
    txt(no_change, 1, "9021");
    txt(no_change, 2, "abc-123");
    num(no_change, 6, 1);
    txt(no_change, 13, "123.45000");
    h.send(packet(204, no_change));
    h.pump(15);
    check(moved == 0 && Read(h.first(301).payload).n.at(11) == 10,
          "identical prices with different textual precision are a no-op");
    h.got.clear();
    num(replace, 6, 1);
    h.send(packet(204, replace));
    h.pump(15);
    check(moved == 1, "price-only Move reaches owner");
    snapshot.orders.front().native_id = "9405";
    snapshot.orders.front().state = OrderState::PartFilled;
    h.send(packet(5, {}));
    h.pump(5);
    check(lost == 1, "DTC disconnect fences owner dispatch");
    h.connect();
    logon();
    query(300, 82);
    const Read restored(h.first(301).payload);
    check(restored.s.at(7) == "9021" && restored.s.at(9) == "9405", "Move alias stable across reconnect");
    query(305, 83);
    h.got.clear();
    add(false);
    const Read duplicate(h.first(301).payload);
    check(submitted == 1 && duplicate.n.at(11) == 3 && duplicate.n.at(10) == 10 && duplicate.s.at(7) == "9021" &&
              duplicate.s.at(27) == "duplicate ClientOrderID; no new order",
          "duplicate ClientOrderID reports the existing order on reconnect");
    Bytes cancel;
    txt(cancel, 1, "9021");
    txt(cancel, 2, "abc-123");
    Bytes wrong;
    txt(wrong, 1, "9021");
    txt(wrong, 2, "other-client-id");
    txt(wrong, 3, "FAKE002");
    h.got.clear();
    h.send(packet(203, wrong));
    await([&] { return h.count(301) != 0; });
    check(cancelled == 0 && Read(h.first(301).payload).n.at(11) == 9,
          "an unrelated account or client ID cannot cancel");
    if (deferred) {
        hold_add = true;
        add(0, "stalled-add");
        await([&] { return deferred_commands[0].has_value(); });
        check(deferred_commands[0] && submitted == 1, "the fixture holds the in-flight Add");
    }
    h.got.clear();
    h.send(packet(203, cancel));
    await([&] { return cancelled == 1 && h.count(301) != 0; });
    check(cancelled == 1 && (!deferred || deferred_commands[0]) && Read(h.first(301).payload).n.at(11) == 3,
          "individual cancellation bypasses a stalled Add on the same connection");
    if (deferred) {
        h.got.clear();
        hold_add = false;
        await([&] { return !deferred_commands[0] && h.count(301) != 0; });
        check(Read(h.first(301).payload).n.at(11) == 8, "stalled Add rejects only after the Cancel completes");
    }
    h.got.clear();
    add(true, "robot-123");
    check(submitted == 2 && snapshot.orders.back().automated && Read(h.first(301).payload).n[10] == 2,
          "authenticated Add propagates explicit automation provenance");
    snapshot.orders.back().state = OrderState::Working;
    h.got.clear();
    Bytes robot_replace;
    txt(robot_replace, 1, "9022");
    txt(robot_replace, 2, "robot-123");
    dbl(robot_replace, 3, 123.46);
    num(robot_replace, 6, 1);
    h.send(packet(204, robot_replace));
    const auto robot_rejection = [&] {
        return std::ranges::find_if(h.got, [](const DtcFrame& frame) {
            if (frame.message_type != 301)
                return false;
            const Read reply(frame.payload);
            const auto client_id = reply.s.find(8);
            return client_id != reply.s.end() && client_id->second == "robot-123" && number_or_zero(reply, 11) == 10;
        });
    };
    await([&] { return robot_rejection() != h.got.end(); });
    check(moved == 1 && robot_rejection() != h.got.end(), "robot-origin DTC Move refused");
    Bytes robot_cancel;
    txt(robot_cancel, 1, "9022");
    txt(robot_cancel, 2, "robot-123");
    h.send(packet(203, robot_cancel));
    await([&] { return cancelled == 2; });
    check(cancelled == 2, "robot-origin DTC Del stays available");
    complete_fol_identity(h.source);
    h.got.clear();
    h.subscribe();
    check(h.count(145) == 2, "trading endpoint subscribed to depth before producer backlog");
    h.got.clear();
    h.source.state.source_snapshot_version += 20;
    h.server.resync_market();
    await([&] { return h.count(145) >= 2; });
    check(h.count(145) == 2 && Read(h.first(145).payload).n.at(13) == h.source.state.source_snapshot_version &&
              h.count(5) == 0 && !h.eof && lost == 1,
          "producer overflow replaces depth without closing authenticated trading connection");
    h.got.clear();
    h.source.state.source_snapshot_version += 5;
    await([&] { return h.count(145) >= 2; });
    check(h.count(145) == 2 && Read(h.first(145).payload).n.at(13) == h.source.state.source_snapshot_version &&
              h.count(5) == 0 && !h.eof,
          "coalesced committed versions also resnapshot without dropping trading");
    const auto reconciled_before_revision = reconciled;
    for (const int phase : {6, 7, 1}) {
        auto id = std::make_shared<moex::plaza2::cgate::FullOrderLogDefinitionIdentity>(
            *h.source.state.full_order_log_definition_identity);
        id->instrument->current_status = phase;
        h.source.state.full_order_log_definition_identity = std::move(id);
        ++h.source.state.definition_revision;
        h.got.clear();
        h.pump(4);
        check(h.count(700) == 1 && h.count(701) == 1 && h.count(5) == 0 && !h.eof && lost == 1 &&
                  reconciled == reconciled_before_revision && cancelled == 2,
              "committed phases keep the trading connection and do not start a disconnect sweep");
    }
    ++h.source.state.definition_revision;
    ++h.source.state.session_provenance.repl_rev;
    h.source.state.crossed_only = h.source.state.crossed_book = true;
    h.source.state.market_data_display_allowed = h.source.state.book_snapshot_current = false;
    h.got.clear();
    h.server.publish_depth_commit();
    h.pump(4);
    check(h.count(700) == 1 && h.count(701) == 1 && h.count(145) == 0 && !h.eof && lost == 1,
          "one authority frame both acknowledges the revision and withdraws crossed depth");
    h.source.state.crossed_only = h.source.state.crossed_book = false;
    h.source.state.market_data_display_allowed = h.source.state.book_snapshot_current = true;
    h.pump(4);
    check(h.count(145) == 2 && !h.eof && lost == 1 && reconciled == reconciled_before_revision && cancelled == 2,
          "uncrossing restores trading display without a disconnect sweep");
    h.got.clear();
    ++h.source.state.session_provenance.repl_rev;
    ++h.source.state.definition_revision;
    h.pump(5);
    check(h.count(700) == 1 && h.count(5) == 0 && !h.eof && reconciled == reconciled_before_revision &&
              submitted == 2 && moved == 1 && cancelled == 2,
          "ready trading provenance acknowledgement does not repeat reconciliation or call an order hook");
    h.got.clear();
    snapshot.orders_current = false;
    snapshot.position.reset();
    ++h.source.state.session_provenance.repl_rev;
    ++h.source.state.definition_revision;
    h.pump(80);
    add(0, "transient-reject");
    check(submitted == 2 && Read(h.first(301).payload).n.at(11) == 8 && h.count(5) == 0 && !h.eof &&
              h.count(700) == 1 && reconciled == reconciled_before_revision,
          "provenance acknowledgement cannot reopen private entry fence or repeat owner reconciliation");
    snapshot.orders_current = true;
    snapshot.position = 0;
    ++snapshot.generation;
    h.got.clear();
    h.pump(80);
    check(h.count(5) == 1 && Read(h.first(5).payload).n.at(2) == 0 && h.eof && lost == 2,
          "new private generation permits reconnect and reports logged-on loss");
    h.connect();
    logon();
    h.send(h.depth());
    h.pump();
    check(h.count(145) == 2, "reconnected trading client receives current depth");
    h.source.state.crossed_only = h.source.state.crossed_book = true;
    h.source.state.market_data_display_allowed = h.source.state.book_snapshot_current = false;
    h.got.clear();
    h.server.publish_depth_commit();
    h.pump(4);
    check(h.count(700) == 1 && h.count(145) == 0 && !h.eof && lost == 2,
          "crossing alone leaves the trading loss callback idle");
    check(::shutdown(h.fd, SHUT_WR) == 0, "test client write-side EOF");
    await([&] { return h.eof; });
    check(h.eof && lost == 3, "real transport EOF during crossing arms authenticated loss notification");
    h.source.state.crossed_only = h.source.state.crossed_book = false;
    h.source.state.market_data_display_allowed = h.source.state.book_snapshot_current = true;
    h.connect();
    logon();
    h.send({2, 0, 1, 0});
    await([&] { return h.eof; });
    check(h.eof && lost == 4, "malformed wire frame arms authenticated loss notification");
    h.connect();
    logon();
    Bytes accounts;
    const auto one_query = packet(400, {});
    // Exceed one production-sized write without exceeding the output queue.
    for (unsigned i = 0; i < 300; ++i)
        accounts.insert(accounts.end(), one_query.begin(), one_query.end());
    h.send(accounts);
    for (unsigned i = 0; i < 100 && h.server.queued_bytes() == 0; ++i) {
        h.server.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(h.server.queued_bytes() > 0, "write-timeout fixture queued an unsent response");
    std::this_thread::sleep_for(std::chrono::milliseconds(180));
    await([&] { return h.eof; });
    check(h.eof && lost == 5, "write timeout arms authenticated loss notification");
    h.connect();
    logon();
    accounts.clear();
    for (unsigned i = 0; i < 800; ++i)
        accounts.insert(accounts.end(), one_query.begin(), one_query.end());
    h.send(accounts);
    await([&] { return h.eof; });
    check(h.eof && lost == 6, "wire backpressure arms authenticated loss notification");
}
void live_test_late_refdata_after_logon() {
    auto c = config();
    c.source_mode = DtcSourceMode::LiveTest;
    c.symbol_id = 17;
    Harness h(c);
    // Implemented security-definition capability is advertised even while
    // the committed source metadata is still cold.
    h.logon();
    check(Read(h.first(2).payload).n[12] == 1, "LiveTest feature capability survives cold REFDATA");
    h.send(h.definition_request());
    h.pump(5);
    check(h.count(509) == 1 && h.count(507) == 0,
          "cold current metadata rejects 506 without falsely emitting a definition");

    h.got.clear();
    mark_live_refdata_proven(h.source);
    h.send(h.definition_request());
    h.pump(5);
    check(h.count(507) == 1 && h.count(509) == 0 && Read(h.first(507).payload).n[9] == 1,
          "same logged-on connection emits a final 507 when committed REFDATA becomes ready");
}
void revoke_and_reconnect() {
    Harness h;
    h.logon();
    h.subscribe();
    h.got.clear();
    h.source.state.market_data_display_allowed = false;
    h.pump(); // unchanged version must still fence
    check(h.count(700) == 1 && h.count(145) == 0 && h.count(5) == 1 && h.eof,
          "revocation fences before depth and closes");
    check(Read(h.first(700).payload).s[1].find("\"market_data_display_allowed\":false") != std::string::npos,
          "revoked authority exposed");
    h.source.state.market_data_display_allowed = true;
    h.connect();
    h.logon();
    h.subscribe();
    check(Read(h.first(145).payload).n[12] == 1, "reconnection needs fresh complete snapshot");
}
void definition_revocation_case(std::string_view name, const std::function<void(Replay&)>& mutate,
                                const std::function<void(Replay&)>& restore,
                                const std::function<void(const Read&)>& check_new_definition) {
    auto c = config();
    c.source_mode = DtcSourceMode::LiveTest;
    c.symbol_id = 17;
    Harness h(c);
    mark_live_refdata_proven(h.source);
    h.logon();
    h.subscribe();
    check(h.count(507) == 1 && h.count(145) == 2, "LiveTest definition established before mutation");
    h.send(h.definition_request());
    h.pump(5);
    check(h.server.has_client() && h.count(507) == 2 && h.count(5) == 0,
          "identical definition request is idempotent without a reconnect cycle");
    const auto source_version = h.source.state.source_snapshot_version;
    h.got.clear();
    mutate(h.source);
    check(h.source.state.source_snapshot_version == source_version,
          "metadata mutation leaves the source book version unchanged");
    h.pump(5);
    check(!h.server.has_client() && h.eof && h.count(145) == 0 && h.count(5) == 1,
          (std::string(name) + ": metadata change closes without publishing another depth batch").c_str());
    check(h.count(700) == 1 && h.count(116) == 1,
          (std::string(name) + ": authority and symbol invalidation precede close").c_str());

    restore(h.source);
    h.connect();
    h.logon();
    h.subscribe();
    check(h.count(507) == 1 && h.count(145) == 2 && Read(h.first(145).payload).n[12] == 1,
          (std::string(name) + ": a new connection gets a final definition and fresh snapshot").c_str());
    check_new_definition(Read(h.first(507).payload));
}
void definition_revocation() {
    const auto unchanged = [](Replay&) {};
    definition_revocation_case(
        "removed description", [](Replay& source) { source.state.description.clear(); },
        [](Replay& source) { source.state.description = "Authoritative TEST future"; },
        [](const Read& definition) {
            check(definition.s.at(5) == "Authoritative TEST future", "fresh description restored");
        });
    definition_revocation_case(
        "changed description", [](Replay& source) { source.state.description = "Revised TEST future"; }, unchanged,
        [](const Read& definition) {
            check(definition.s.at(5) == "Revised TEST future", "new description reaches fresh 507");
        });
    definition_revocation_case(
        "removed currency", [](Replay& source) { source.state.currency.clear(); },
        [](Replay& source) { source.state.currency = "RUB"; },
        [](const Read& definition) { check(definition.s.at(28) == "RUB", "fresh currency restored"); });
    definition_revocation_case(
        "unsupported changed currency", [](Replay& source) { source.state.currency = "USD"; },
        [](Replay& source) { source.state.currency = "RUB"; },
        [](const Read& definition) { check(definition.s.at(28) == "RUB", "unsupported currency never reaches 507"); });
    definition_revocation_case(
        "removed contract size", [](Replay& source) { source.state.contract_size.clear(); },
        [](Replay& source) { source.state.contract_size = "10"; },
        [](const Read& definition) { check(definition.f.at(29) == 10, "fresh contract size restored"); });
    definition_revocation_case(
        "changed contract size", [](Replay& source) { source.state.contract_size = "20"; }, unchanged,
        [](const Read& definition) { check(definition.f.at(29) == 20, "new contract size reaches fresh 507"); });
    definition_revocation_case(
        "removed tick value", [](Replay& source) { source.state.currency_value_per_increment.clear(); },
        [](Replay& source) { source.state.currency_value_per_increment = "2.5"; },
        [](const Read& definition) { check(definition.f.at(8) == 2.5F, "fresh tick value restored"); });
    definition_revocation_case(
        "changed tick value", [](Replay& source) { source.state.currency_value_per_increment = "3.75"; }, unchanged,
        [](const Read& definition) { check(definition.f.at(8) == 3.75F, "new tick value reaches fresh 507"); });
    definition_revocation_case(
        "new REFDATA generation",
        [](Replay& source) {
            auto& state = source.state;
            state.definition_source_provenance.lifenum = 13;
            state.future_instruments_provenance.lifenum = 13;
            state.future_sess_contents_provenance.lifenum = 13;
            state.session_provenance.lifenum = 13;
            state.future_vcb_provenance.lifenum = 13;
            state.future_vcb_lifenum = 13;
        },
        unchanged,
        [](const Read& definition) {
            check(definition.n.at(33) == 123, "new generation retains instrument identity");
        });
}
void partial_output_revocation() {
    auto c = config();
    c.source_mode = DtcSourceMode::LiveTest;
    c.symbol_id = 17;
    c.max_write_bytes_per_poll = 64;
    Harness h(c);
    mark_live_refdata_proven(h.source);
    h.source.state.description.assign(512, 'X');
    const auto initial_definition = validate_dtc_security_definition(h.source.state, DtcSourceMode::LiveTest);
    check(initial_definition.available(), initial_definition.reason.c_str());
    h.logon();
    h.subscribe();
    check(h.count(507) == 1, "maximum-sized LiveTest description reaches the independent 507 decoder");
    h.got.clear();
    const auto request = h.definition_request();
    h.send(request);
    for (unsigned i = 0; i < 20 && h.server.queued_bytes() == 0; ++i) {
        h.server.poll();
        if (h.server.queued_bytes() == 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(h.server.queued_bytes() > 0 && h.server.security_definition_responses_fully_written() == 1,
          ("single oversized 507 remains incomplete after bounded socket write (queued=" +
           std::to_string(h.server.queued_bytes()) + ", client=" + (h.server.has_client() ? "true" : "false") +
           ", completed=" + std::to_string(h.server.security_definition_responses_fully_written()) +
           ", error=" + h.server.last_error() + ")")
              .c_str());
    h.source.state.contract_size = "20";
    h.server.poll();
    check(!h.server.has_client() && h.server.queued_bytes() == 0,
          "definition change closes instead of splicing a logoff into partial output");
    h.pump(5);
    check(h.eof && h.count(5) == 0, "partially written response is closed without appending a LOGOFF header");
    std::string decoder_error;
    check(!h.decoder.finish(decoder_error), "partial DTC frame is not completed with a different message");
}
void rejects() {
    for (float value : {0.0F, -1.0F, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()}) {
        auto c = config();
        c.currency_value_per_increment = value;
        Harness h(c);
        h.logon();
        h.subscribe();
        check(h.count(509) == 1 && h.count(507) == 0 && h.count(145) == 0,
              "missing or invalid currency value per increment rejects metadata and depth");
    }
    {
        Harness h;
        h.source.security_definitions = false;
        h.logon(false);
        h.send(h.definition_request());
        h.pump(5);
        check(h.count(509) == 1 && h.count(507) == 0,
              "unsupported source security definitions reject 506 without emitting 507");
        h.source.security_definitions = true;
        h.got.clear();
        h.send(h.definition_request());
        h.pump(5);
        check(h.count(509) == 1 && h.count(507) == 0,
              "a capability denied at logon requires a fresh connection before upgrade");
    }
    {
        Harness h;
        h.source.optimistic_capabilities = true;
        const auto capabilities = h.source.capabilities();
        check(capabilities.accounts && capabilities.positions && capabilities.orders && capabilities.order_entry,
              "optimistic replay fixture exposes malicious account and order capabilities");
        h.logon();
        h.got.clear();
        h.send(packet(201, {}));
        h.pump(5);
        check(h.count(5) == 1 && h.eof && h.count(301) == 0,
              "read-only server does not propagate optimistic account/order capability");
        check(Read(h.first(5).payload).n[2] == 1, "optimistic capability request is fenced without reconnect");
    }
    for (std::uint8_t encoding : {0, 1, 2, 3, 5}) {
        Harness h;
        h.send({16, 0, 6, 0, 8, 0, 0, 0, encoding, 0, 0, 0, 'D', 'T', 'C', 0});
        h.pump(5);
        check(h.eof && h.count(7) == 0, "unsupported encoding rejected explicitly");
    }
    for (unsigned type : {201U, 203U, 204U, 208U, 209U, 210U, 300U, 303U, 305U, 309U, 400U, 601U, 607U, 10206U}) {
        Harness h;
        h.logon();
        h.got.clear();
        h.send(packet(type, {}));
        h.pump(5);
        check(h.count(5) == 1 && h.eof && h.count(301) == 0, "trading/account request rejected and disconnected");
        check(Read(h.first(5).payload).n[2] == 1, "prohibited request no reconnect");
    }
    {
        Harness h;
        h.logon();
        h.send(h.depth());
        h.pump(5);
        check(h.count(121) == 1 && h.count(145) == 0, "depth requires final definition");
    }
    {
        Harness h;
        h.send(packet(1, {8, 8}));
        h.pump(5);
        check(h.eof, "logon before negotiation fails");
    }
    {
        Harness h;
        h.send({3, 0, 6, 0});
        h.pump(5);
        check(h.eof, "invalid frame size fails");
    }
    {
        Harness h;
        h.send({1, 16, 6, 0});
        h.pump(5);
        check(h.eof, "oversized frame fails before allocation");
    }
    {
        Harness h;
        h.logon();
        h.send(packet(506, {10, 255, 255, 255}));
        h.pump(5);
        check(h.eof, "truncated protobuf fails");
    }
    {
        Harness h;
        h.logon();
        Bytes p;
        txt(p, 2, "\xc0\xaf");
        h.send(packet(506, p));
        h.pump(5);
        check(h.eof && h.count(507) == 0, "malformed UTF-8 request rejected");
    }
    {
        auto c = config();
        c.description = "\xff";
        Harness h(c);
        h.logon();
        h.subscribe();
        check(h.count(509) == 1 && h.count(507) == 0 && h.count(145) == 0, "malformed UTF-8 source metadata rejected");
    }
    {
        Harness h;
        h.source.state.levels[1].source_row_id = 0;
        h.logon();
        h.subscribe();
        check(h.count(145) == 0 && h.eof, "missing CGate identity never synthesized");
    }
}
void float32_wire_representability() {
    {
        Replay source;
        mark_live_refdata_proven(source);
        const auto ordinary_tick = validate_dtc_security_definition(source.state, DtcSourceMode::LiveTest);
        check(ordinary_tick.available() && ordinary_tick.definition->min_price_increment == 0.01F,
              "supported fractional tick remains a positive DTC float32 increment");

        source.state.contract_size = "0.00000001";
        const auto fractional_lot = validate_dtc_security_definition(source.state, DtcSourceMode::LiveTest);
        check(fractional_lot.available() && fractional_lot.definition->contract_size == 0.00000001F &&
                  fractional_lot.definition->contract_size_source == "0.00000001",
              "fractional lot volume is displayed and preserves exact source units");

        source.state.contract_size = "16777217";
        const auto lossy_lot_volume = validate_dtc_security_definition(source.state, DtcSourceMode::LiveTest);
        check(!lossy_lot_volume.available() &&
                  lossy_lot_volume.reason ==
                      "current fut_instruments.lot_volume cannot be represented exactly by DTC float32 ContractSize",
              "lot_volume that rounds at the float32 integer precision boundary is unavailable");
    }
    {
        Harness exact;
        exact.source.state.levels[0].volume = 16777216;
        exact.logon();
        exact.subscribe();
        check(exact.count(145) == 2 && Read(exact.first(145).payload).f[3] == 16777216.0F,
              "largest consecutive float32 integer quantity is preserved on the wire");
    }
    {
        Harness lossy;
        lossy.source.state.levels[0].volume = 16777217;
        lossy.logon();
        lossy.subscribe();
        check(lossy.count(145) == 0 && lossy.eof && lossy.count(5) == 1 &&
                  lossy.server.last_error() == "DTC depth quantity is not exactly representable as float32",
              "source quantity that rounds from 16777217 to 16777216 is rejected before depth publication");
    }
}
void bounds() {
    {
        Harness h;
        h.source.state.levels.resize(1);
        h.logon();
        h.subscribe();
        check(h.count(145) == 1, "one-sided single-level snapshot");
        Read d(h.first(145).payload);
        check(d.n[7] == 1 && d.n[15] == 1, "single row uses FINAL_TRUE which also opens idle batch in Kairos");
    }
    {
        Harness h;
        h.logon();
        h.subscribe();
        h.got.clear();
        h.source.state.levels.clear();
        ++h.source.state.source_snapshot_version;
        h.pump();
        check(h.eof && h.count(5) == 1 && h.count(145) == 0,
              "empty book explicitly rejects and disconnects stale book");
    }
    {
        auto c = config();
        c.max_queued_bytes = 384;
        Harness h(c);
        h.logon();
        h.subscribe();
        check(h.eof && h.server.queued_bytes() <= 384 && h.count(145) == 0,
              "atomic batch queue limit fences without completed depth");
    }
    {
        auto c = config();
        c.idle_timeout = std::chrono::milliseconds(3);
        Harness h(c);
        h.pump(10);
        check(h.eof, "idle negotiation timeout");
    }
    {
        Harness h;
        h.logon();
        h.subscribe();
        h.got.clear();
        h.source.state.levels[0].price_scaled = -100001;
        h.source.state.levels.push_back({.price_scaled = -100002,
                                         .volume = 1,
                                         .side = DtcDepthSide::Bid,
                                         .source_row_id = 9010,
                                         .source_sequence = 57});
        ++h.source.state.source_snapshot_version;
        h.pump();
        check(h.count(145) == 3, "multiple levels sorted per side");
    }
}
void full_order_log_borrowed_status() {
    Harness h;
    h.source.incremental = h.source.state.full_order_log = h.source.borrow_status = true;
    h.source.state.definition_revision = 1;
    h.logon();
    h.subscribe();
    h.got.clear();
    const auto snapshots = h.source.full_snapshot_calls, copies = h.source.status_copy_calls;
    for (unsigned n = 0; n < 100; ++n)
        h.server.publish_depth_commit();
    h.pump(2);
    check(h.source.full_snapshot_calls == snapshots && h.source.status_copy_calls == copies && h.count(140) == 0,
          "unchanged FOL revision borrows status without metadata/depth copies");
    for (unsigned n = 0; n < 3; ++n) {
        ++h.source.state.source_snapshot_version;
        h.source.changes = {{.price_scaled = 1000000, .volume = 10 + n, .side = DtcDepthSide::Bid, .depth_level = 1}};
        h.server.publish_depth_commit();
    }
    h.pump(3);
    check(h.count(140) == 3 && h.count(145) == 0 && !h.eof,
          "several native commits before socket polling remain incremental");
    std::uint64_t sequence = 1, version = 9;
    for (const auto& frame : h.got)
        if (frame.message_type == 140) {
            const Read row(frame.payload);
            check(row.n.at(14) == ++sequence && row.n.at(15) == ++version && row.n.at(13) == 73 && row.n.at(8) == 1,
                  "queued commits preserve atomic end markers and contiguous sequence/epoch");
        }
    h.got.clear();
    ++h.source.state.definition_revision;
    h.source.state.min_step = "0.02";
    h.pump(3);
    check(h.eof && h.count(5) == 1, "new metadata token revalidates and retires a stale definition");
    Harness invalid;
    invalid.source.incremental = invalid.source.state.full_order_log = invalid.source.borrow_status = true;
    invalid.source.state.definition_revision = 1;
    invalid.logon();
    invalid.subscribe();
    invalid.got.clear();
    invalid.source.state.market_data_display_allowed = false;
    invalid.pump(3);
    check(invalid.eof && invalid.count(5) == 1, "same revision cannot hide an immediate loss of display authority");
}
moex::plaza2::cgate::FullOrderLogDefinitionIdentity& edit_fol_identity(DtcMarketDataSnapshot& s) {
    auto identity = std::make_shared<moex::plaza2::cgate::FullOrderLogDefinitionIdentity>(
        s.full_order_log_definition_identity ? *s.full_order_log_definition_identity
                                             : moex::plaza2::cgate::FullOrderLogDefinitionIdentity{});
    s.full_order_log_definition_identity = identity;
    return *identity;
}
void complete_fol_identity(Replay& source) {
    // Synthetic fully recorded terms; this is not reconstructed native evidence.
    mark_live_refdata_proven(source);
    auto& s = source.state;
    s.full_order_log = source.incremental = source.borrow_status = true;
    s.definition_revision = 1;
    auto& identity = edit_fol_identity(s);
    identity.complete = true;
    identity.future_instruments_fixed_sha256.assign(64, 'a');
    identity.future_sess_contents_fixed_sha256.assign(64, 'b');
    identity.matching_id = 1;
    identity.session_status_lifenum = 21;
    identity.instrument_status_lifenum = 22;
    auto& instrument = identity.instrument.emplace();
    instrument.isin_id = static_cast<std::int32_t>(s.isin_id);
    instrument.sess_id = s.session_id;
    instrument.kind = moex::plaza2::private_state::InstrumentKind::kFuture;
    instrument.isin = s.symbol;
    instrument.short_isin = "ALZ6";
    instrument.name = s.description;
    instrument.min_step = s.min_step;
    instrument.roundto = 2;
    instrument.lot_volume = 10;
    instrument.lot_volume_units = 1000000000;
    instrument.has_current_status = instrument.current_status_refdata_bound = true;
    instrument.current_session_member = true;
    instrument.current_status = 1;
    instrument.definition_source_provenance = s.definition_source_provenance;
    instrument.future_vcb_provenance = s.future_vcb_provenance;
    auto& terms = instrument.future_session_terms.emplace();
    terms.isin_id = instrument.isin_id;
    terms.sess_id = s.session_id;
    instrument.settlement_price = "10";
    terms.settlement_price = moex::plaza2::private_state::SessionDecimal{1000000};
    terms.raw_limit_up = terms.raw_limit_down = moex::plaza2::private_state::SessionDecimal{100000};
    terms.min_step = moex::plaza2::private_state::SessionDecimal{1000};
    terms.lot_volume_units = instrument.lot_volume_units;
    terms.source = s.future_sess_contents_provenance;
    terms.bounds = evaluate_future_price_bounds(terms);
    identity.session.emplace().sess_id = s.session_id;
    identity.session->has_current_status = true;
    identity.session->current_status = 1;
}

using moex::plaza2::cgate::FullOrderLogNativeRow;
void verify_clearing_session(FullOrderLogNativeRow before, FullOrderLogNativeRow after, std::string_view expected,
                             std::string_view wire_value) {
    auto cfg = config();
    cfg.source_mode = DtcSourceMode::LiveTest;
    Harness h(cfg);
    complete_fol_identity(h.source);
    const auto publish = [&](FullOrderLogNativeRow row) {
        std::ranges::sort(row.columns, {}, &moex::plaza2::cgate::FullOrderLogNativeColumn::name);
        const bool session = row.table == "fut_sess_contents";
        auto& s = h.source.state;
        auto& id = edit_fol_identity(s);
        auto& i = *id.instrument;
        auto& source = session ? s.future_sess_contents_provenance : s.future_instruments_provenance;
        source.repl_rev = row.repl_rev;
        s.definition_source_provenance = i.definition_source_provenance = source;
        if (session)
            i.future_session_terms->source = source;
        for (const auto& c : row.columns) {
            if (c.name == "state")
                i.state = i.current_session_state = c.raw_hex == "01000000" ? 1 : 5;
            if (c.name == "limit_up") {
                auto& terms = *i.future_session_terms;
                terms.raw_limit_up->units = c.raw_hex == "0510000000000001000000" ? 100000 : 200000;
                terms.bounds = evaluate_future_price_bounds(terms);
            }
        }
        // Reduced native witnesses stand in for two distinct validated fixed digests.
        row.fixed_sha256.assign(64, row.repl_rev == before.repl_rev ? 'a' : 'b');
        (session ? id.future_sess_contents_fixed_sha256 : id.future_instruments_fixed_sha256) = row.fixed_sha256;
        (session ? id.future_sess_contents_row : id.future_instruments_row) =
            std::make_shared<FullOrderLogNativeRow>(std::move(row));
        ++s.definition_revision;
    };
    publish(before);
    h.logon();
    h.subscribe();
    check(!h.eof && h.count(145) == 2, "subscribed before clearing");
    h.got.clear();
    publish(after);
    h.pump(3);
    if (expected.empty()) {
        check(h.eof && h.count(5) == 1, "clearing with an unapproved field must log off");
        return;
    }
    check(!h.eof && !h.count(5) && !h.count(145) && h.count(700) == 1 && h.count(701) == 1,
          "clearing acknowledged once without logoff or depth resnapshot");
    const auto text = Read(h.first(701).payload).s.at(3);
    check(text.find("change=" + std::string(expected) + ";") != text.npos && text.find(wire_value) != text.npos,
          "clearing acknowledgement includes categories and new native clearing value");
}
static void clearing_republication_fixtures() {
    {
        FullOrderLogNativeRow before{.table = "fut_sess_contents", .terms_proven = true, .repl_rev = 2292};
        before.columns.push_back({"base_contract_code", "c25", "414c5253004e5900000000000000000000000000000000000000"});
        before.columns.push_back({"name", "c75",
                                  "d4fcfef7e5f0f1edfbe920eaeeedf2f0e0eaf220414c52532d31322e3236003236000000000000000000"
                                  "00000000000000000000000000000000000000000000000000000000000000000000"});
        before.columns.push_back({"replRev", "i8", "f408000000000000"});
        before.columns.push_back({"short_isin", "c25", "414c5a3600000000000000000000000000000000000000000000"});
        before.columns.push_back({"step_price_clr", "d16.5", "0510000000000000000000"});
        auto after = before;
        after.repl_rev = 2651;
        after.columns[0].raw_hex = "414c5253004e59004d0000000000000000000000000000000000";
        after.columns[1].raw_hex = "d4fcfef7e5f0f1edfbe920eaeeedf2f0e0eaf220414c52532d31322e323600323600e520e8ece5ededf"
                                   "be50020cfe8ddebd1e800e5ededfbe500e2e5ededfbe520e8ece5ededfbe500000000";
        after.columns[2].raw_hex = "5b0a000000000000";
        after.columns[3].raw_hex = "414c5a3600004c54000000000000000000000000000000000000";
        after.columns[4].raw_hex = "0510000000000001000000";
        const auto value = "step_price_clr=d16.5:0510000000000000000000->d16.5:0510000000000001000000";
        verify_clearing_session(before, after, "clearing", value);
        auto deposit_before = before;
        auto deposit_after = after;
        deposit_before.columns.push_back({"buy_deposit", "d16.2", "02100000000000000100"});
        deposit_after.columns.push_back({"buy_deposit", "d16.2", "02100000000000000200"});
        verify_clearing_session(deposit_before, deposit_after, "", value);
        before.columns.push_back({"limit_up", "d16.5", "0510000000000001000000"});
        after.columns.push_back({"limit_up", "d16.5", "0510000000000002000000"});
        verify_clearing_session(before, after, "limits and clearing", value);
        before.columns.push_back({"state", "i4", "01000000"});
        after.columns.push_back({"state", "i4", "05000000"});
        verify_clearing_session(before, after, "status and limits and clearing", value);
    }
    {
        FullOrderLogNativeRow before{.table = "fut_instruments", .terms_proven = true, .repl_rev = 110};
        before.columns.push_back({"base_contract_code", "c25", "414c525300000000000000000000000000000000000000000000"});
        before.columns.push_back({"isin", "c25", "414c52532d31322e323600000000000000000000000000000000"});
        before.columns.push_back({"name", "c75",
                                  "d4fcfef7e5f0f1edfbe920eaeeedf2f0e0eaf220414c52532d31322e3236000000000000000000000000"
                                  "00000000000000000000000000000000000000000000000000000000000000000000"});
        before.columns.push_back({"replRev", "i8", "6e00000000000000"});
        before.columns.push_back({"short_isin", "c25", "414c5a3600000000000000000000000000000000000000000000"});
        before.columns.push_back({"step_price_clr", "d16.5", "0510000000000000000000"});
        auto after = before;
        after.repl_rev = 490;
        after.columns[0].raw_hex = "414c5253004e59004d0000000000000000000000000000000000";
        after.columns[1].raw_hex = "414c52532d31322e323600323600000000000000000000000000";
        after.columns[2].raw_hex = "d4fcfef7e5f0f1edfbe920eaeeedf2f0e0eaf220414c52532d31322e323600323600e520e8ece5ededf"
                                   "be50020cfe8ddebd1e800e5ededfbe500e2e5ededfbe520e8ece5ededfbe500000000";
        after.columns[3].raw_hex = "ea01000000000000";
        after.columns[4].raw_hex = "414c5a3600004c54000000000000000000000000000000000000";
        after.columns[5].raw_hex = "0510000000000001000000";
        verify_clearing_session(before, after, "clearing",
                                "step_price_clr=d16.5:0510000000000000000000->d16.5:0510000000000001000000");
        before.columns.push_back({"step_price", "d16.5", "0510000000000001000000"});
        after.columns.push_back({"step_price", "d16.5", "0510000000000002000000"});
        verify_clearing_session(before, after, "", "");
    }
    {
        FullOrderLogNativeRow before{.table = "fut_sess_contents", .terms_proven = true, .repl_rev = 2651};
        before.columns.push_back({"name", "c75",
                                  "d4fcfef7e5f0f1edfbe920eaeeedf2f0e0eaf220414c52532d31322e323600323600e520e8ece5ededfb"
                                  "e50020cfe8ddebd1e800e5ededfbe500e2e5ededfbe520e8ece5ededfbe500000000"});
        before.columns.push_back({"replRev", "i8", "5b0a000000000000"});
        before.columns.push_back({"settlement_price_clr", "d16.5", "051000000000345b000000"});
        auto after = before;
        after.repl_rev = 2958;
        after.columns[0].raw_hex = "d4fcfef7e5f0f1edfbe920eaeeedf2f0e0eaf220414c52532d31322e32360032360020e8ece5ededfbe"
                                   "500e500e50000e8ece5ededfbe500edeee2e5ededfbe520e8ece5ededfbe500000000";
        after.columns[1].raw_hex = "8e0b000000000000";
        after.columns[2].raw_hex = "0510000000003462000000";
        const auto value = "settlement_price_clr=d16.5:051000000000345b000000->d16.5:0510000000003462000000";
        verify_clearing_session(before, after, "clearing", value);
        before.columns.push_back({"state", "i4", "01000000"});
        after.columns.push_back({"state", "i4", "05000000"});
        verify_clearing_session(before, after, "status and clearing", value);
    }
}

void full_order_log_provenance_policy() {
    auto c = config();
    c.source_mode = DtcSourceMode::LiveTest;
    Harness h(c);
    complete_fol_identity(h.source);
    h.logon();
    h.subscribe();
    check(h.count(507) == 1 && h.count(145) == 2 && !h.eof, "complete synthetic FOL terms subscribe");
    h.got.clear();
    ++h.source.state.definition_revision;
    ++h.source.state.session_provenance.repl_rev;
    h.pump(3);
    check(h.count(700) == 1 && h.count(701) == 1 && h.count(5) == 0 && h.count(145) == 0 && !h.eof,
          "provenance-only revision emits one authority and one log without logout or resnapshot");
    const Read revision(h.first(700).payload);
    check(revision.s.at(1).find("\"definition_revision\":2") != std::string::npos &&
              revision.s.at(1).find("\"stream_epoch\":73") != std::string::npos &&
              Read(h.first(701).payload).s.at(3).find("session_repl_rev=76->77") != std::string::npos,
          "authority bumps metadata revision and provenance log identifies source revisions");
    h.got.clear();
    ++h.source.state.source_snapshot_version;
    h.source.changes = {{.price_scaled = 1000000, .volume = 17, .side = DtcDepthSide::Bid, .depth_level = 1}};
    h.server.publish_depth_commit();
    h.pump(4);
    const Read next(h.first(140).payload);
    check(h.count(140) == 1 && next.n.at(13) == 73 && next.n.at(14) == 2 && next.n.at(15) == 10 && next.n.at(8) == 1 &&
              next.f.at(4) == 17 && h.count(700) == 0 && !h.eof,
          "provenance acknowledgement preserves the next atomic batch, epoch and final level quantity");
    h.got.clear();
    h.pump(3);
    check(h.count(700) == 0 && h.count(140) == 0, "unchanged metadata is acknowledged exactly once");

    const auto acknowledge = [&](std::string_view kind) {
        ++h.source.state.definition_revision;
        h.got.clear();
        h.pump(3);
        check(!h.eof && h.count(5) == 0 && h.count(145) == 0 && h.count(700) == 1 && h.count(701) == 1,
              "an admitted metadata transition retains the connection and depth sequence");
        const auto text = Read(h.first(701).payload).s.at(3);
        check(text.find("change=" + std::string(kind) + ";") != std::string::npos, "correct REFDATA change reason");
        const auto& id = *h.source.state.full_order_log_definition_identity;
        const auto authority = Read(h.first(700).payload).s.at(1);
        check(authority.find("\"instrument_status\":" + std::to_string(id.instrument->current_status)) !=
                      std::string::npos &&
                  authority.find("\"session_status\":" + std::to_string(id.session->current_status)) !=
                      std::string::npos,
              "700 carries current status from both committed status streams");
    };
    auto& state = h.source.state;
    const auto republish = [&](bool contents) {
        auto& i = *edit_fol_identity(state).instrument;
        auto& p = contents ? state.future_sess_contents_provenance : state.future_instruments_provenance;
        ++p.repl_rev;
        state.definition_source_provenance = i.definition_source_provenance = p;
        if (contents)
            i.future_session_terms->source = p;
    };
    edit_fol_identity(state).session->state = 1; // First session_state row also fills a zero session.state.
    acknowledge("status");
    for (const int phase : {5, 6, 7, 1, 4}) {
        auto& status = edit_fol_identity(state);
        status.session->current_status = phase;
        status.instrument->current_status = phase;
        acknowledge("status");
        ++state.session_provenance.repl_rev;
        edit_fol_identity(state).session->state = phase;
        acknowledge("status");
        republish(true);
        auto& i = *edit_fol_identity(state).instrument;
        i.state = i.current_session_state = phase;
        acknowledge("status");
    }
    for (const bool contents : {false, true, false, true}) {
        republish(contents);
        acknowledge("revision only");
    }

    for (const int which : {0, 1, 2}) {
        republish(true);
        auto& i = *edit_fol_identity(state).instrument;
        auto& terms = *i.future_session_terms;
        if (which == 0) {
            i.settlement_price = "11";
            terms.settlement_price = moex::plaza2::private_state::parse_session_decimal(i.settlement_price);
        } else if (which == 1) {
            ++terms.raw_limit_up->units;
        } else {
            ++terms.raw_limit_down->units;
        }
        terms.bounds = evaluate_future_price_bounds(terms);
        acknowledge("limits");
    }

    republish(true);
    auto& corrupt = *edit_fol_identity(state).instrument->future_session_terms;
    ++corrupt.raw_limit_down->units; // Deliberately retain the old effective bound.
    ++state.definition_revision;
    h.got.clear();
    h.pump(3);
    check(h.eof && h.count(5) == 1, "new limit terms with stale effective bounds log off");

    using Change = std::function<void(DtcMarketDataSnapshot&)>;
    std::vector<Change> changes;
#define FOL_CHANGE(expression) changes.emplace_back([](DtcMarketDataSnapshot& s) { expression; })
#define INSTRUMENT_CHANGE(expression) FOL_CHANGE(auto& i = *edit_fol_identity(s).instrument; expression)
#define SESSION_CHANGE(expression) FOL_CHANGE(auto& t = *edit_fol_identity(s).session; expression)
    FOL_CHANGE(s.symbol += "x");
    FOL_CHANGE(s.underlying_board += "x");
    FOL_CHANGE(s.min_step = "0.02");
    FOL_CHANGE(s.description += "x");
    FOL_CHANGE(s.currency = "USD");
    FOL_CHANGE(s.contract_size = "20");
    FOL_CHANGE(s.currency_value_per_increment = "3");
    FOL_CHANGE(++s.isin_id);
    FOL_CHANGE(++s.session_id);
    FOL_CHANGE(s.future_vcb_base_contract_code += "x");
    FOL_CHANGE(++s.future_vcb_base_contract_id);
    FOL_CHANGE(edit_fol_identity(s).complete = false);
    FOL_CHANGE(edit_fol_identity(s).future_instruments_fixed_sha256.clear());
    FOL_CHANGE(edit_fol_identity(s).future_instruments_fixed_sha256.front() = 'c');
    FOL_CHANGE(edit_fol_identity(s).future_sess_contents_fixed_sha256.clear());
    FOL_CHANGE(edit_fol_identity(s).future_sess_contents_fixed_sha256.front() = 'd');
    FOL_CHANGE(edit_fol_identity(s).instrument.reset());
    FOL_CHANGE(edit_fol_identity(s).session.reset());
    FOL_CHANGE(++edit_fol_identity(s).matching_id);
    FOL_CHANGE(++edit_fol_identity(s).session_status_lifenum);
    FOL_CHANGE(++edit_fol_identity(s).instrument_status_lifenum);
    FOL_CHANGE(edit_fol_identity(s).session_status_lifenum = 0);
    FOL_CHANGE(edit_fol_identity(s).instrument_status_lifenum = 0);
    INSTRUMENT_CHANGE(++i.isin_id);
    INSTRUMENT_CHANGE(++i.sess_id);
    INSTRUMENT_CHANGE(i.kind = moex::plaza2::private_state::InstrumentKind::kOption);
    INSTRUMENT_CHANGE(i.isin += "x");
    INSTRUMENT_CHANGE(i.short_isin += "x");
    INSTRUMENT_CHANGE(i.name += "x");
    INSTRUMENT_CHANGE(i.base_contract_code += "x");
    INSTRUMENT_CHANGE(++i.base_contract_id);
    INSTRUMENT_CHANGE(i.future_vcb_join_status = moex::plaza2::private_state::FutureVcbJoinStatus::Resolved);
    INSTRUMENT_CHANGE(i.future_vcb_currency += "x");
    INSTRUMENT_CHANGE(i.future_vcb_board_md += "x");
    INSTRUMENT_CHANGE(++i.fut_isin_id);
    INSTRUMENT_CHANGE(++i.option_series_id);
    INSTRUMENT_CHANGE(++i.inst_term);
    INSTRUMENT_CHANGE(++i.roundto);
    INSTRUMENT_CHANGE(++i.lot_volume);
    INSTRUMENT_CHANGE(++*i.lot_volume_units);
    INSTRUMENT_CHANGE(++i.trade_mode_id);
    INSTRUMENT_CHANGE(++i.state);
    INSTRUMENT_CHANGE(i.current_session_member = false);
    INSTRUMENT_CHANGE(++i.current_session_state);
    INSTRUMENT_CHANGE(i.has_current_status = false);
    INSTRUMENT_CHANGE(i.current_status_refdata_bound = false);
    INSTRUMENT_CHANGE(++i.current_status_session_epoch);
    INSTRUMENT_CHANGE(++i.signs);
    INSTRUMENT_CHANGE(i.put = true);
    INSTRUMENT_CHANGE(i.is_spread = true);
    INSTRUMENT_CHANGE(i.min_step = "0.02");
    INSTRUMENT_CHANGE(i.step_price += "1");
    INSTRUMENT_CHANGE(i.step_price_curr += "1");
    INSTRUMENT_CHANGE(i.settlement_price += "1");
    INSTRUMENT_CHANGE(i.strike += "1");
    INSTRUMENT_CHANGE(++i.last_trade_date);
    INSTRUMENT_CHANGE(++i.group_mask);
    INSTRUMENT_CHANGE(++i.trade_period_access);
    INSTRUMENT_CHANGE(i.legs.push_back({1, 1, 1}));
    INSTRUMENT_CHANGE(i.future_session_terms.reset());
    INSTRUMENT_CHANGE(i.future_session_terms->raw_limit_down.reset());
    INSTRUMENT_CHANGE(i.future_session_terms->settlement_price.reset());
    INSTRUMENT_CHANGE(++i.future_session_terms->isin_id);
    INSTRUMENT_CHANGE(++i.future_session_terms->sess_id);
    INSTRUMENT_CHANGE(++i.future_session_terms->settlement_price->units);
    INSTRUMENT_CHANGE(++i.future_session_terms->raw_limit_up->units);
    INSTRUMENT_CHANGE(++i.future_session_terms->raw_limit_down->units);
    INSTRUMENT_CHANGE(++i.future_session_terms->min_step->units);
    INSTRUMENT_CHANGE(++*i.future_session_terms->lot_volume_units);
    INSTRUMENT_CHANGE(++i.future_session_terms->repl_id);
    INSTRUMENT_CHANGE(i.future_session_terms->bounds.lower = moex::plaza2::private_state::SessionDecimal{1});
    INSTRUMENT_CHANGE(i.future_session_terms->bounds.upper = moex::plaza2::private_state::SessionDecimal{2});
    INSTRUMENT_CHANGE(i.future_session_terms->bounds.formula_confirmed = false);
    INSTRUMENT_CHANGE(i.future_session_terms->bounds.interval_valid = false);
    SESSION_CHANGE(++t.sess_id);
    SESSION_CHANGE(++t.begin);
    SESSION_CHANGE(++t.end);
    SESSION_CHANGE(t.has_current_status = false);
    SESSION_CHANGE(t.eve_on = true);
    SESSION_CHANGE(++t.eve_begin);
    SESSION_CHANGE(++t.eve_end);
    SESSION_CHANGE(t.mon_on = true);
    SESSION_CHANGE(++t.mon_begin);
    SESSION_CHANGE(++t.mon_end);
    SESSION_CHANGE(++t.settl_sess_begin);
    SESSION_CHANGE(++t.clr_sess_begin);
    SESSION_CHANGE(++t.settl_price_calc_time);
    SESSION_CHANGE(++t.settl_sess_t1_begin);
    SESSION_CHANGE(++t.margin_call_fix_schedule);
    FOL_CHANGE(++s.stream_epoch);
    FOL_CHANGE(++s.market_data_authority_epoch);
    FOL_CHANGE(s.market_data_display_allowed = false);
    using Provenance = moex::plaza2::private_state::SourceRowProvenance;
    using SourceField = std::function<Provenance&(DtcMarketDataSnapshot&)>;
    const std::array<SourceField, 8> sources{
        [](auto& s) -> Provenance& { return s.definition_source_provenance; },
        [](auto& s) -> Provenance& { return s.future_instruments_provenance; },
        [](auto& s) -> Provenance& { return s.future_sess_contents_provenance; },
        [](auto& s) -> Provenance& { return s.session_provenance; },
        [](auto& s) -> Provenance& { return s.future_vcb_provenance; },
        [](auto& s) -> Provenance& { return edit_fol_identity(s).instrument->definition_source_provenance; },
        [](auto& s) -> Provenance& { return edit_fol_identity(s).instrument->future_vcb_provenance; },
        [](auto& s) -> Provenance& { return edit_fol_identity(s).instrument->future_session_terms->source; }};
    for (std::size_t source_index = 0; source_index < sources.size(); ++source_index) {
        const auto& source = sources[source_index];
        changes.emplace_back([source](auto& s) { ++source(s).lifenum; });
        changes.emplace_back([source](auto& s) { source(s).present = false; });
        changes.emplace_back([source](auto& s) { source(s).repl_rev = 0; });
        changes.emplace_back([source](auto& s) { source(s).table_code = moex::plaza2::projection::kNoTableCode; });
        changes.emplace_back([source](auto& s) { source(s).stream_code = moex::plaza2::projection::kNoStreamCode; });
        Harness revision_only(c);
        complete_fol_identity(revision_only.source);
        revision_only.logon();
        revision_only.subscribe();
        revision_only.got.clear();
        ++source(revision_only.source.state).repl_rev;
        ++revision_only.source.state.definition_revision;
        revision_only.pump(3);
        if (source_index == 3)
            check(revision_only.count(700) == 1 && revision_only.count(5) == 0 && !revision_only.eof,
                  "fully recorded session-row revision alone retains FOL session");
        else
            check(revision_only.count(5) == 1 && revision_only.eof,
                  "partly recorded vendor instrument/VCB table revisions remain strict");
    }
#undef SESSION_CHANGE
#undef INSTRUMENT_CHANGE
#undef FOL_CHANGE
    for (const auto& change : changes) {
        Harness changed(c);
        complete_fol_identity(changed.source);
        changed.logon();
        changed.subscribe();
        changed.got.clear();
        ++changed.source.state.definition_revision;
        ++changed.source.state.session_provenance.repl_rev;
        change(changed.source.state);
        changed.pump(3);
        check(changed.count(5) == 1 && changed.eof,
              "each visible/complete instrument/session/authority term change still logs off");
    }
    for (const std::string column : {"sort_order", "buy_deposit"}) {
        Harness changed(c);
        complete_fol_identity(changed.source);
        auto& state = changed.source.state;
        using NativeRow = moex::plaza2::cgate::FullOrderLogNativeRow;
        auto initial = std::make_shared<NativeRow>();
        initial->table = "fut_instruments";
        initial->columns.push_back({column, "i4", "01000000", false});
        edit_fol_identity(state).future_instruments_row = initial;
        changed.logon();
        changed.subscribe();
        changed.got.clear();
        auto replacement = std::make_shared<NativeRow>(*initial);
        replacement->columns.front().raw_hex = "02000000";
        auto& id = edit_fol_identity(state);
        id.future_instruments_row = replacement;
        id.future_instruments_fixed_sha256.front() = 'c';
        ++state.future_instruments_provenance.repl_rev;
        id.instrument->definition_source_provenance = state.definition_source_provenance =
            state.future_instruments_provenance;
        ++state.definition_revision;
        changed.pump(3);
        check(changed.eof && changed.count(5) == 1, "changed fixed native column logs off");
        check(Read(changed.first(5).payload).s.at(1).find(column + "=i4:01000000->i4:02000000") != std::string::npos,
              "LOGOFF identifies the changed fixed native column and its two values");
    }
    for (const bool fol : {false, true}) {
        Harness legacy(c);
        complete_fol_identity(legacy.source);
        legacy.source.state.full_order_log = fol;
        legacy.source.state.full_order_log_definition_identity = {}; // actual V1 reader's unavailable proof
        legacy.logon();
        legacy.subscribe();
        legacy.got.clear();
        ++legacy.source.state.definition_revision;
        ++legacy.source.state.session_provenance.repl_rev;
        legacy.pump(3);
        check(legacy.count(5) == 1 && legacy.eof,
              "AGGR and unrecorded legacy FOL metadata retain strict revision-change logout");
    }
}
int replay_legacy_refdata(const char* path) {
    std::ifstream file(path, std::ios::binary);
    const std::string contents{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    check(file.eof() || file.good(), "read captured REFDATA companion");
    check(contents.starts_with("MOEXFOL_REFDATA_V1\n"), "historical replay requires the actual V1 companion");
    const auto rows = moex::plaza2::cgate::parse_full_order_log_refdata(contents);
    const auto first = std::find_if(rows.begin(), rows.end(), [](const auto& row) {
        return row.available && row.isin_id > 0 && !row.isin.empty() && !row.min_step.empty();
    });
    check(first != rows.end(), "captured metadata has an available instrument");
    Harness h; // Explicit synthetic replay economics/depth, never filled into captured terms.
    h.source.state.full_order_log = h.source.incremental = h.source.borrow_status = true;
    const auto apply = [&](const auto& row) {
        auto& s = h.source.state;
        s.isin_id = row.isin_id;
        s.symbol = row.isin;
        s.min_step = row.min_step;
        s.session_id = row.sess_id;
        s.definition_source_provenance = row.instrument_source;
        s.session_provenance = row.session_source;
        s.full_order_log_definition_identity.reset(); // V1 cannot prove complete terms.
        ++s.definition_revision;
    };
    apply(*first);
    h.logon();
    h.subscribe();
    check(h.count(507) == 1 && h.count(145) != 0 && !h.eof, "historical metadata replay starts local DTC session");
    const auto initial_revision = first->session_source.repl_rev;
    std::size_t updates{};
    for (auto row = std::next(first); row != rows.end(); ++row) {
        if (!row->available || row->isin_id != first->isin_id)
            continue;
        h.got.clear();
        apply(*row);
        ++updates;
        h.pump(3);
        if (h.eof) {
            check(h.count(5) == 1, "unrecorded historical terms force explicit DTC logout");
            std::cout << "{\"captured_metadata_rows_applied\":" << updates + 1
                      << ",\"initial_session_repl_rev\":" << initial_revision
                      << ",\"logout_session_repl_rev\":" << row->session_source.repl_rev
                      << ",\"logout_after_capture_sequence\":" << row->effective_after_sequence
                      << ",\"complete_terms_recorded\":false,\"strict_logout\":true,"
                         "\"synthetic_display_bindings\":true,\"full_book_replay\":false}\n";
            return 0;
        }
    }
    check(false, "historical sequence did not exercise a strict metadata logout");
    return 2;
}
void full_order_log_committed_depth() {
    auto c = config();
    c.max_depth_levels = 64;
    Harness h(c);
    h.source.incremental = h.source.state.full_order_log = true;
    h.source.state.levels.clear();
    for (unsigned i = 0; i < 32; ++i) {
        h.source.state.levels.push_back(
            {.price_scaled = 1000000 - static_cast<std::int64_t>(i) * 10000, .volume = 5, .side = DtcDepthSide::Bid});
        h.source.state.levels.push_back(
            {.price_scaled = 2000000 + static_cast<std::int64_t>(i) * 10000, .volume = 7, .side = DtcDepthSide::Ask});
    }
    h.logon();
    auto request = h.definition_request();
    const auto depth = h.depth(1, 0, 0);
    request.insert(request.end(), depth.begin(), depth.end());
    h.send(request);
    h.pump();
    check(h.count(145) == 64, "FullOrderLog serves more than AGGR20 levels on both sides");
    const Read first(h.first(145).payload);
    check(first.n.at(15) == 64 && !first.n.contains(19) && !first.n.contains(20),
          "FullOrderLog snapshot has no fabricated per-level CGate identities");
    h.got.clear();
    h.source.changes = {{.price_scaled = 1000000, .volume = 11, .side = DtcDepthSide::Bid, .depth_level = 1},
                        {.price_scaled = 2000000, .volume = 0, .side = DtcDepthSide::Ask, .depth_level = 1}};
    ++h.source.state.source_snapshot_version;
    h.source.state.committed_at = std::chrono::steady_clock::now();
    h.server.publish_depth_commit();
    check(h.server.queued_bytes() > 0 && h.server.last_commit_to_queue_ns() > 0,
          "TN_COMMIT queues the actual frame before returning to the owner");
    h.pump();
    check(h.count(140) == 2 && h.count(145) == 0, "committed sparse changes emit incremental frames");
    std::vector<Read> rows;
    for (const auto& frame : h.got)
        if (frame.message_type == 140)
            rows.emplace_back(frame.payload);
    check(rows[0].f.at(3) == 10 && rows[0].f.at(4) == 11 && rows[0].n.at(5) == 1 && rows[0].n.at(6) == 1 &&
              rows[0].n.at(8) == 3 && rows[0].n.at(9) == 1 && rows[0].n.at(13) == 73 && rows[0].n.at(14) == 2 &&
              rows[0].n.at(15) == 10,
          "DTC140 uses official fields and shared commit metadata");
    check(rows[1].f.at(3) == 20 && rows[1].f.at(4) == 0 && rows[1].n.at(5) == 2 && rows[1].n.at(6) == 2 &&
              rows[1].n.at(8) == 1 && rows[1].n.at(14) == 2,
          "zero quantity deletes the price level and closes the atomic batch");
    h.got.clear();
    h.server.publish_depth_commit();
    h.pump(2);
    check(h.count(140) == 0, "same commit cannot publish twice");
    h.source.changes.clear();
    ++h.source.state.source_snapshot_version;
    h.server.publish_depth_commit();
    h.pump(2);
    check(h.count(140) == 0, "deeper unchanged positions advance the source without a wire batch");
    ++h.source.state.source_snapshot_version;
    h.server.publish_depth_commit();
    ++h.source.state.source_snapshot_version;
    h.source.changes = {{.price_scaled = 1000000, .volume = 12, .side = DtcDepthSide::Bid, .depth_level = 1}};
    h.server.publish_depth_commit();
    h.pump(5);
    check(h.count(140) == 1 && Read(h.first(140).payload).n.at(14) == 3,
          "source revision jumps preserve consecutive DTC batch sequence");
    h.got.clear();
    h.source.state.source_snapshot_version += 2;
    h.server.publish_depth_commit();
    h.pump(5);
    check(h.eof && h.count(140) == 0 && Read(h.first(5).payload).n.at(2) == 0,
          "missed owner commit fences lost positional updates and permits a fresh snapshot");
    h.connect();
    h.logon();
    auto fresh = h.definition_request();
    const auto full = h.depth(1, 0, 0);
    fresh.insert(fresh.end(), full.begin(), full.end());
    h.send(fresh);
    h.pump();
    check(h.count(145) == 64 && Read(h.first(145).payload).n.at(12) == 1,
          "missed commit recovery starts a new connection with a complete snapshot");
    {
        Harness limited(c);
        limited.source.incremental = limited.source.state.full_order_log = true;
        limited.logon();
        limited.subscribe();
        check(limited.count(121) == 0 && limited.count(145) == 2,
              "finite client depth remains compatible with existing Kairos subscriptions");
        limited.got.clear();
        limited.send(limited.depth(1, 0, 0));
        limited.pump();
        check(limited.count(145) == 2, "full-depth request remains available after partial-depth rejection");
    }
    {
        Harness empty(c);
        empty.source.incremental = empty.source.state.full_order_log = true;
        empty.source.state.levels.clear();
        empty.source.state.empty_book = true;
        empty.source.state.source_snapshot_version = 1;
        empty.logon();
        empty.subscribe();
        check(empty.count(507) == 1 && empty.count(145) == 0 && !empty.eof && empty.count(5) == 0,
              "initial empty full book stays subscribed without an invented quote");
        const auto control = Read(empty.first(700).payload).s.at(1);
        check(control.find("\"source_kind\":\"full_order_log\"") != std::string::npos &&
                  control.find("\"book_state\":\"empty\"") != std::string::npos &&
                  control.find("\"depth_snapshot\":{\"empty\":true,\"dtc_batch_sequence\":1") != std::string::npos &&
                  control.find("\"level_count\":0") != std::string::npos,
              "700 explicitly marks a completed empty snapshot with no quote row");
        empty.got.clear();
        empty.source.state.empty_book = false;
        empty.source.state.source_snapshot_version = 2;
        empty.source.changes = {{.price_scaled = 1000000,
                                 .volume = 3,
                                 .side = DtcDepthSide::Bid,
                                 .exchange_moment_ns = 1759651234567890123ULL,
                                 .depth_level = 1}};
        empty.server.publish_depth_commit();
        empty.pump();
        check(empty.count(140) == 1 && empty.count(145) == 0 && !empty.eof,
              "first nonempty commit follows the empty snapshot as a normal incremental batch");
        const auto row = Read(empty.first(140).payload);
        check(row.n.at(2) == 1759651234567ULL && row.n.at(14) == 2 && row.n.at(15) == 2,
              "DTC increments preserve exchange milliseconds and consecutive batch metadata");
    }
    {
        Harness crossed(c);
        crossed.source.incremental = crossed.source.state.full_order_log = true;
        crossed.logon();
        crossed.subscribe();
        crossed.got.clear();
        crossed.source.state.crossed_only = crossed.source.state.crossed_book = true;
        crossed.source.state.market_data_display_allowed = crossed.source.state.book_snapshot_current = false;
        crossed.server.publish_depth_commit();
        crossed.pump(5);
        check(!crossed.eof && crossed.count(5) == 0 && crossed.count(700) == 1 && crossed.count(145) == 0 &&
                  crossed.count(140) == 0 &&
                  Read(crossed.first(700).payload).s.at(1).find("\"book_state\":\"crossed\"") != std::string::npos,
              "crossed source withdraws authority without publishing invalid prices");
        crossed.source.state.crossed_only = crossed.source.state.crossed_book = false;
        crossed.source.state.market_data_display_allowed = crossed.source.state.book_snapshot_current = true;
        ++crossed.source.state.source_snapshot_version;
        crossed.pump();
        check(!crossed.eof && crossed.count(5) == 0 && crossed.count(145) == 2 && crossed.count(140) == 0 &&
                  crossed.count(700) == 2,
              "uncrossing publishes one fresh snapshot on the same connection");
        crossed.source.state.crossed_only = crossed.source.state.crossed_book = true;
        crossed.source.state.market_data_display_allowed = crossed.source.state.book_snapshot_current = false;
        crossed.server.publish_depth_commit();
        ++crossed.source.state.stream_epoch;
        crossed.pump();
        check(crossed.eof, "crossing cannot mask a stream epoch change");
    }
    {
        Harness startup(c);
        startup.source.incremental = startup.source.state.full_order_log = true;
        startup.source.state.book_snapshot_current = startup.source.state.market_data_display_allowed = false;
        startup.logon();
        startup.subscribe();
        check(startup.eof && startup.count(145) == 0 && Read(startup.first(5).payload).n.at(2) == 0,
              "full-book startup with ready definition but pending ONLINE permits reconnect");
        startup.source.state.book_snapshot_current = startup.source.state.market_data_display_allowed = true;
        startup.connect();
        startup.logon();
        startup.subscribe();
        check(startup.count(507) == 1 && startup.count(145) == 2,
              "ONLINE commit after startup permits a fresh definition and snapshot");
    }
    {
        Harness recovery(c);
        recovery.source.incremental = recovery.source.state.full_order_log = true;
        recovery.logon();
        recovery.subscribe();
        check(recovery.count(145) == 2, "full-depth client starts before listener recovery");
        recovery.got.clear();
        recovery.source.state.book_snapshot_current = recovery.source.state.market_data_display_allowed = false;
        ++recovery.source.state.stream_epoch;
        ++recovery.source.state.market_data_authority_epoch;
        recovery.server.publish_depth_commit(); // runner invokes this synchronously on invalidation
        recovery.pump(5);
        check(recovery.eof && recovery.count(140) == 0 && recovery.count(700) == 1 && recovery.count(116) == 1 &&
                  Read(recovery.first(5).payload).n.at(2) == 0 && Read(recovery.first(116).payload).n.at(2) == 1,
              "recoverable listener invalidation withdraws authority and permits DTC reconnect");
        recovery.source.state.book_snapshot_current = recovery.source.state.market_data_display_allowed = true;
        recovery.source.state.source_snapshot_version = 1;
        recovery.connect();
        recovery.logon();
        recovery.subscribe();
        check(recovery.count(145) == 2 && Read(recovery.first(145).payload).n.at(11) == 74,
              "healthy composite recovery establishes a fresh DTC snapshot and stream epoch");
    }
    {
        auto bounded = c;
        bounded.max_queued_bytes = 2048;
        Harness overflow(bounded);
        overflow.source.incremental = overflow.source.state.full_order_log = true;
        overflow.logon();
        auto request = overflow.definition_request();
        const auto depth = overflow.depth(1, 0, 0);
        request.insert(request.end(), depth.begin(), depth.end());
        overflow.send(request);
        overflow.pump();
        check(overflow.count(145) == 2, "bounded full-depth client starts healthy");
        overflow.got.clear();
        overflow.source.changes.assign(
            100, {.price_scaled = 1000000, .volume = 2, .side = DtcDepthSide::Bid, .depth_level = 1});
        ++overflow.source.state.source_snapshot_version;
        overflow.server.publish_depth_commit();
        overflow.pump(5);
        check(overflow.eof && overflow.count(140) == 0, "oversized commit closes without a partial incremental batch");
    }
}
void throwing_source() {
    for (unsigned mode : {1U, 2U}) {
        Harness h;
        h.logon();
        h.subscribe();
        check(h.count(145) == 2, "source healthy before injected failure");
        h.got.clear();
        h.source.failure_mode = mode;
        // No incoming request: this exercises sampling in subscribed poll,
        // outside the request-handler exception boundary.
        h.pump(5);
        check(h.eof && !h.server.has_client() && h.server.queued_bytes() == 0 && h.count(145) == 0,
              "throwing source disconnects and drops pending output without escaping poll");
        check(h.server.last_error() == "DTC source failure", "source failure diagnostic retained");
        h.source.failure_mode = 0;
        h.connect();
        h.logon();
        h.subscribe();
        check(h.count(145) == 2, "owner and listener survive source failure for fresh session");
    }
}
// Opt-in process fixture for the Rust Kairos integration test. Stdout is a
// single decimal port line; diagnostics belong on stderr. No live source is
// constructed, and source polling remains on the socket owner's thread.
int serve_fixture() {
    Replay source;
    DtcReadOnlyServer server(source, config());
    std::string error;
    if (!server.start(error)) {
        std::cerr << error << '\n';
        return 1;
    }
    std::cout << server.port() << '\n' << std::flush;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    bool connected = false;
    while (std::chrono::steady_clock::now() < deadline) {
        server.poll();
        if (server.has_client())
            connected = true;
        else if (connected)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    server.stop();
    return 0;
}

int serve_live507_fixture(std::uint32_t symbol_id, DtcSourceMode source_mode) {
    Replay source;
    if (source_mode == DtcSourceMode::LiveTest)
        mark_live_refdata_proven(source);
    auto server_config = config();
    server_config.port = 0;
    server_config.source_mode = source_mode;
    server_config.symbol_id = symbol_id;
    DtcReadOnlyServer server(source, server_config);
    std::string error;
    if (!server.start(error)) {
        std::cerr << error << '\n';
        return 1;
    }
    std::cout << server.port() << '\n' << std::flush;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    bool connected = false;
    while (std::chrono::steady_clock::now() < deadline) {
        server.poll();
        if (server.has_client())
            connected = true;
        else if (connected)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    server.stop();
    return connected ? 0 : 2;
}

int serve_live507_revocation_fixture() {
    Replay source;
    mark_live_refdata_proven(source);
    const auto initial_book_version = source.state.source_snapshot_version;
    auto server_config = config();
    server_config.port = 0;
    server_config.source_mode = DtcSourceMode::LiveTest;
    server_config.symbol_id = 7;
    DtcReadOnlyServer server(source, server_config);
    std::string error;
    if (!server.start(error)) {
        std::cerr << error << '\n';
        return 1;
    }
    std::cout << server.port() << '\n' << std::flush;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    unsigned client_sessions = 0;
    bool was_connected = false;
    bool metadata_revoked = false;
    while (std::chrono::steady_clock::now() < deadline) {
        server.poll();
        const bool connected = server.has_client();
        if (connected && !was_connected)
            ++client_sessions;

        // Wait for the first real 507 bytes to be fully written to the local
        // socket, then revoke only a definition term. The AGGR book version
        // remains byte-for-byte unchanged for this same-client fence test.
        if (client_sessions == 1 && connected && !metadata_revoked &&
            server.security_definition_responses_fully_written() > 0) {
            source.state.description = "Revised TEST future";
            source.state.currency_value_per_increment = "3.75";
            metadata_revoked = true;
        }

        if (client_sessions == 2 && !connected && was_connected)
            break;
        was_connected = connected;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const bool completed = client_sessions == 2 && metadata_revoked &&
                           server.security_definition_responses_fully_written() >= 2 &&
                           source.state.source_snapshot_version == initial_book_version;
    server.stop();
    if (!completed)
        std::cerr << "LiveTest metadata-revocation fixture did not complete two clean local sessions\n";
    return completed ? 0 : 2;
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::string_view(argv[1]) == "--replay-legacy-refdata")
        return replay_legacy_refdata(argv[2]);
    if (argc == 2 && std::string(argv[1]) == "--serve-fixture")
        return serve_fixture();
    if (argc == 4 && std::string(argv[1]) == "--serve-live507-fixture") {
        char* end = nullptr;
        const auto parsed = std::strtoul(argv[2], &end, 10);
        if (!end || *end != '\0' || parsed == 0 || parsed > UINT32_MAX ||
            (std::string_view(argv[3]) != "live" && std::string_view(argv[3]) != "replay"))
            return 2;
        return serve_live507_fixture(static_cast<std::uint32_t>(parsed), std::string_view(argv[3]) == "live"
                                                                             ? DtcSourceMode::LiveTest
                                                                             : DtcSourceMode::Replay);
    }
    if (argc == 2 && std::string(argv[1]) == "--serve-live507-revocation-fixture")
        return serve_live507_revocation_fixture();
    if (argc != 1) {
        std::cerr << "Usage: connector_host_dtc_server_test [--serve-fixture|--serve-live507-fixture ID live|replay|"
                     "--serve-live507-revocation-fixture]\n";
        return 2;
    }
    replay_roundtrip();
    live_test_metadata_and_auth();
    manual_trading_reconnect(false);
    manual_trading_reconnect(true);
    live_test_late_refdata_after_logon();
    revoke_and_reconnect();
    definition_revocation();
    partial_output_revocation();
    rejects();
    float32_wire_representability();
    bounds();
    full_order_log_borrowed_status();
    clearing_republication_fixtures();
    full_order_log_provenance_policy();
    full_order_log_committed_depth();
    throwing_source();
    std::cout << "DTC loopback E2E: negotiation, definitions, UTF-8, authority, signed depth, replay, revocation, "
                 "rejection and bounds passed\n";
}
