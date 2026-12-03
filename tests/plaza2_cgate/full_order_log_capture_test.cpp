#include "full_order_log_test_support.hpp"
#include "fixtures/server_schema.hpp"
#include "moex/plaza2/cgate/plaza2_full_order_log_backfill.hpp"
#include "moex/plaza2/cgate/plaza2_full_order_log_capture.hpp"
#include "moex/plaza2/cgate/plaza2_full_order_log_refdata.hpp"
#include "moex/plaza2/cgate/plaza2_text.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <latch>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>
#include <unistd.h>
using namespace full_order_log_test;
namespace fs = std::filesystem;
using Kind = Plaza2ListenerEventKind;
static bool refused(const auto& action) {
    try {
        action();
        return false;
    } catch (const std::exception&) {
        return true;
    }
}
static auto bytes(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<char>(std::istreambuf_iterator<char>(f), {});
}
// Synthetic server-only column and field padding; no generated field codes are supplied.
static FullOrderLogNativeRowPtr native_fixture(int rev = 1, int order = 8, char padding = 'a', bool null_order = false,
                                               int isin = 11, int limit = 5) {
    using namespace moex::plaza2;
    Plaza2RawTableBinding t{.name = "fut_sess_contents",
                            .fields = {{"replID", "i8", 0, 8, 0},
                                       {"replRev", "i8", 8, 8, 1},
                                       {"replAct", "i8", 16, 8, 2},
                                       {"sess_id", "i4", 24, 4, 3},
                                       {"isin_id", "i4", 28, 4, 4},
                                       {"name", "c4", 32, 5, 5},
                                       {"sort_order", "i4", 40, 4, 6},
                                       {"time", "t", 44, 10, 7},
                                       {"limit_up", "i4", 56, 4, 8}},
                            .row_size = 60};
    std::array<std::byte, 60> bytes{};
    auto put = [&](auto value, auto at) { std::memcpy(bytes.data() + at, &value, sizeof(value)); };
    put(std::int64_t{34}, 0);
    put(std::int64_t{rev}, 8);
    put(std::int32_t{321}, 24);
    put(std::int32_t{isin}, 28);
    put('X', 32);
    put(padding, 35);
    put(padding, 38);
    put(std::int32_t{order}, 40);
    put(padding, 51);
    put(std::int32_t{limit}, 56);
    std::array<std::uint8_t, 9> nulls{};
    nulls[6] = null_order;
    const std::array<std::int64_t, 1> selected{11};
    return full_order_log_native_row({.kind = Kind::StreamData,
                                      .stream_code = generated::StreamCode::kFortsRefdataRepl,
                                      .table_code = generated::TableCode::kFortsRefdataReplFutSessContents,
                                      .raw_payload = bytes,
                                      .raw_nulls = nulls,
                                      .raw_table = &t},
                                     selected);
}
static void test_native_refdata_digest() {
    auto base = native_fixture(), republish = native_fixture(2, 8, 'b', false, 11, 6), changed = native_fixture(2, 9);
    require(base && !native_fixture(1, 8, 'a', false, 12), "selected raw row only");
    require(base->columns.size() == 9 && base->fixed_sha256 == republish->fixed_sha256 &&
                encode_full_order_log_native_row(*base) != encode_full_order_log_native_row(*republish),
            "replRev, limit, tail bytes, struct/alignment padding do not change fixed digest; raw fields stay exact");
    require(changed->fixed_sha256 != base->fixed_sha256 &&
                native_fixture(1, 8, 'a', true)->fixed_sha256 != base->fixed_sha256,
            "unprojected sort_order and null flag are fixed proof");
    auto text = encode_full_order_log_native_row(*base);
    auto narrowed = text;
    auto off = narrowed.find("limit_up:i4:0:05000000");
    require(off != narrowed.npos, "mutable integer fixture");
    narrowed.erase(off + std::string_view("limit_up:i4:0:").size(), 2);
    require(refused([&] { (void)decode_full_order_log_native_row(base->table, narrowed, base->fixed_sha256); }),
            "truncated mutable value cannot pass its unchanged inventory and fixed SHA");

    require(encode_full_order_log_native_row(
                *decode_full_order_log_native_row(base->table, text, base->fixed_sha256)) == text,
            "V3 native column bytes round trip");
    require(refused([&] { (void)decode_full_order_log_native_row(base->table, text, changed->fixed_sha256); }),
            "V3 reader recomputes fixed digest");
    require(full_order_log_changed_columns({.future_sess_contents_row = base}, {.future_sess_contents_row = changed})
                    .find("fut_sess_contents.sort_order=i4:08000000->i4:09000000") != std::string::npos,
            "changed column log preserves name and exact values");
}
static FullOrderLogNativeRowPtr complete_native_fixture(bool session, int isin, int sess, std::int64_t rev,
                                                        std::int64_t physical) {
    using namespace moex::plaza2;
    const auto table = session ? generated::TableCode::kFortsRefdataReplFutSessContents
                               : generated::TableCode::kFortsRefdataReplFutInstruments;
    Plaza2RawTableBinding t{.name = session ? "fut_sess_contents" : "fut_instruments"};
    for (const auto& f : test::server_schema_fields(table)) {
        t.fields.push_back({std::string(f.field_name), std::string(f.type_token), f.native_offset, f.storage_size_bytes,
                            t.fields.size()});
        t.row_size = std::max(t.row_size, f.native_offset + f.storage_size_bytes);
    }
    std::vector<std::byte> bytes(t.row_size);
    const auto put = [&](std::string_view name, auto v) {
        auto it = std::ranges::find(t.fields, name, &Plaza2RawFieldBinding::name);
        std::memcpy(bytes.data() + it->offset, &v, sizeof(v));
    };
    put("isin_id", isin);
    if (session)
        put("sess_id", sess);
    put("replID", physical);
    put("replRev", rev);
    return full_order_log_native_row({.kind = Kind::StreamData,
                                      .stream_code = generated::StreamCode::kFortsRefdataRepl,
                                      .table_code = table,
                                      .raw_payload = bytes,
                                      .raw_table = &t},
                                     std::array<std::int64_t, 1>{isin});
}
static std::string native_witness(const FullOrderLogNativeRowPtr& row) {
    using namespace moex::plaza2;
    bool session = row->table == "fut_sess_contents";
    const auto code = session ? generated::TableCode::kFortsRefdataReplFutSessContents
                              : generated::TableCode::kFortsRefdataReplFutInstruments;
    auto col = encode_full_order_log_native_row(*row) + "\t" + row->fixed_sha256;
    return "1\t1\t1\t" + std::to_string(row->isin_id) + "\t0\t\t\t\t\t" + std::to_string(row->sess_id) + "\t" +
           std::to_string(static_cast<std::uint32_t>(code)) + "\t" + std::to_string(row->repl_rev) + "\t7\t0\t0\t\t" +
           (session ? "\t\t" + col : col + "\t\t") + "\tnative\n";
}
static void test_complete_refdata_terms() {
    namespace ps = moex::plaza2::private_state;
    namespace g = moex::plaza2::generated;
    FullOrderLogRefdataRow row;
    row.isin_id = 11;
    row.available = true;
    row.isin = "TEST-11";
    row.short_code = "T11";
    row.min_step = "0.00100";
    row.decimals = 3;
    row.sess_id = 321;
    row.instrument_source = {g::StreamCode::kFortsRefdataRepl, g::TableCode::kFortsRefdataReplFutSessContents, 2, 7,
                             true};
    row.session_source = {g::StreamCode::kFortsRefdataRepl, g::TableCode::kFortsRefdataReplSession, 3, 7, true};
    row.future_instruments_source = {g::StreamCode::kFortsRefdataRepl, g::TableCode::kFortsRefdataReplFutInstruments, 4,
                                     7, true};
    row.future_sess_contents_source = row.instrument_source;
    row.future_vcb_source = {g::StreamCode::kFortsRefdataRepl, g::TableCode::kFortsRefdataReplFutVcb, 5, 7, true};
    row.effective_after_sequence = 1;
    row.effective_utc_ns = 2;
    row.effective_monotonic_ns = 3;
    auto& identity = row.definition_identity;
    identity.matching_id = 1;
    identity.session_status_lifenum = 7;
    identity.instrument_status_lifenum = 8;
    identity.complete = true;
    identity.instrument = ps::InstrumentSnapshot{
        .isin_id = 11,
        .sess_id = 321,
        .kind = ps::InstrumentKind::kFuture,
        .isin = row.isin,
        .short_isin = row.short_code,
        .name = std::string("raw\tname\0bytes", 14),
        .base_contract_code = "TEST",
        .base_contract_id = 17,
        .future_vcb_join_status = ps::FutureVcbJoinStatus::Resolved,
        .future_vcb_currency = "RUB",
        .future_vcb_board_md = "CETS",
        .future_vcb_provenance = row.future_vcb_source,
        .definition_source_provenance = row.instrument_source,
        .fut_isin_id = 19,
        .option_series_id = 20,
        .inst_term = 21,
        .roundto = 3,
        .lot_volume = 22,
        .lot_volume_units = 2200000000,
        .trade_mode_id = 23,
        .state = 24,
        .current_session_member = true,
        .current_session_state = 25,
        .has_current_status = true,
        .current_status = 26,
        .current_status_refdata_bound = true,
        .current_status_session_epoch = 27,
        .signs = 28,
        .put = true,
        .is_spread = true,
        .min_step = "0.00100",
        .step_price = "1.00000",
        .step_price_curr = "1.00000",
        .settlement_price = "12.00000",
        .strike = "13.00000",
        .last_trade_date = 29,
        .group_mask = 30,
        .trade_period_access = 31,
        .legs = {{32, 33, 1}},
        .future_session_terms = ps::FutureSessionTerms{.isin_id = 11,
                                                       .sess_id = 321,
                                                       .settlement_price = ps::SessionDecimal{1200000},
                                                       .raw_limit_up = ps::SessionDecimal{200000},
                                                       .raw_limit_down = ps::SessionDecimal{100000},
                                                       .min_step = ps::SessionDecimal{100},
                                                       .lot_volume_units = 2200000000,
                                                       .repl_id = 34,
                                                       .source = row.future_sess_contents_source,
                                                       .bounds = {.lower = ps::SessionDecimal{1100000},
                                                                  .upper = ps::SessionDecimal{1400000},
                                                                  .formula_confirmed = true,
                                                                  .interval_valid = true}}};
    identity.session = ps::TradingSessionSnapshot{.sess_id = 321,
                                                  .begin = 1,
                                                  .end = 2,
                                                  .state = 3,
                                                  .has_current_status = true,
                                                  .current_status = 4,
                                                  .eve_on = true,
                                                  .eve_begin = 5,
                                                  .eve_end = 6,
                                                  .mon_on = true,
                                                  .mon_begin = 7,
                                                  .mon_end = 8,
                                                  .settl_sess_begin = 9,
                                                  .clr_sess_begin = 10,
                                                  .settl_price_calc_time = 11,
                                                  .settl_sess_t1_begin = 12,
                                                  .margin_call_fix_schedule = 13};
    const auto projected = serialize_full_order_log_refdata_row(row);
    const auto v2 = projected.substr(0, projected.find("\t\t\t\t\tmetadata\n"));
    require(v2 != projected && parse_full_order_log_refdata(std::string(kFullOrderLogRefdataHeaderV2) + v2 + '\n')[0]
                                       .definition_identity == identity,
            "V2 remains readable without native proof");
    require(refused([&] { (void)parse_full_order_log_refdata(std::string(kFullOrderLogRefdataHeader) + projected); }),
            "V3 cannot claim complete while both native proofs are absent");
    identity.future_instruments_row = complete_native_fixture(false, 11, 0, 4, 12);
    identity.future_sess_contents_row = complete_native_fixture(true, 11, 321, 2, 34);
    identity.future_instruments_fixed_sha256 = identity.future_instruments_row->fixed_sha256;
    identity.future_sess_contents_fixed_sha256 = identity.future_sess_contents_row->fixed_sha256;
    const auto witnesses = std::string(kFullOrderLogRefdataHeader) + native_witness(identity.future_instruments_row) +
                           native_witness(identity.future_sess_contents_row);
    auto old = complete_native_fixture(true, 11, 321, 1, 7);
    auto sparse = [&](const auto& owner, std::int64_t rev, bool null_keys) {
        Plaza2RawTableBinding t{.name = "fut_sess_contents",
                                .fields = {{"replID", "i8", 0, 8, 0},
                                           {"replRev", "i8", 8, 8, 1},
                                           {"replAct", "i8", 16, 8, 2},
                                           {"sess_id", "i4", 24, 4, 3},
                                           {"isin_id", "i4", 28, 4, 4}},
                                .row_size = 32};
        std::array<std::byte, 32> bytes{};
        auto put = [&](auto v, std::size_t at) { std::memcpy(bytes.data() + at, &v, sizeof(v)); };
        put(owner->repl_id, 0);
        put(rev, 8);
        put(std::int64_t{1}, 16);
        if (!null_keys) {
            put(std::int32_t{321}, 24);
            put(std::int32_t{11}, 28);
        }
        std::array<std::uint8_t, 5> nulls{0, 0, 0, std::uint8_t(null_keys), std::uint8_t(null_keys)};
        FullOrderLogNativeRows owners;
        owners.apply(g::TableCode::kFortsRefdataReplFutSessContents, owner);
        return full_order_log_native_row({.kind = Kind::StreamData,
                                          .stream_code = g::StreamCode::kFortsRefdataRepl,
                                          .table_code = g::TableCode::kFortsRefdataReplFutSessContents,
                                          .raw_payload = bytes,
                                          .raw_nulls = nulls,
                                          .raw_table = &t},
                                         std::array<std::int64_t, 1>{11}, &owners);
    };
    auto sparse_witness = native_witness(sparse(old, 3, true));
    require(parse_full_order_log_refdata(std::string(kFullOrderLogRefdataHeader) + native_witness(old) + sparse_witness)
                .empty(),
            "strict reader verifies sparse tombstone attribution from earlier physical row");
    require(refused([&] { (void)parse_full_order_log_refdata(witnesses + sparse_witness); }),
            "retired or missing sparse owner refused");
    auto explicit_old = native_witness(sparse(old, 3, false));
    require(parse_full_order_log_refdata(witnesses + explicit_old + serialize_full_order_log_refdata_row(row)).size() ==
                1,
            "explicit tombstone cannot erase different physical replacement in archive");
    const auto encoded = serialize_full_order_log_refdata_row(row);
    auto decoded = parse_full_order_log_refdata(witnesses + encoded);
    require(decoded.size() == 1 && static_cast<const FullOrderLogRefdataValue&>(decoded[0]) == row,
            "V3 complete projected terms bind to both complete native witnesses");
    for (const auto mutation : {0, 1, 2, 3}) {
        auto wrong = row;
        if (mutation == 0)
            wrong.sess_id++;
        if (mutation == 1)
            wrong.future_sess_contents_source.repl_rev++;
        if (mutation == 2)
            wrong.definition_identity.instrument->future_session_terms->repl_id++;
        if (mutation == 3)
            wrong.future_instruments_source.lifenum++;
        require(refused([&] {
                    (void)parse_full_order_log_refdata(witnesses + serialize_full_order_log_refdata_row(wrong));
                }),
                "mismatched session, revision, physical source, or LifeNum refuses native metadata proof");
    }
    for (auto col : {"limit_up", "limit_down", "state", "settlement_price"}) {
        auto raw = encode_full_order_log_native_row(*identity.future_sess_contents_row);
        auto start = raw.find("," + std::string(col) + ":");
        require(start != raw.npos, "mutable column fixture");
        auto end = raw.find(',', start + 1);
        raw.erase(start, (end == raw.npos ? raw.size() : end) - start);
        require(refused([&] {
                    (void)decode_full_order_log_native_row("fut_sess_contents", raw,
                                                           identity.future_sess_contents_fixed_sha256);
                }),
                "deleting an excluded column with fixed SHA intact fails the negotiated inventory digest");
    }
    auto malformed = v2.substr(0, v2.size() - 1);
    require(refused([&] {
                (void)parse_full_order_log_refdata(std::string(kFullOrderLogRefdataHeaderV2) + malformed + '\n');
            }),
            "V2 refuses a truncated complete-terms payload");
    const auto legacy =
        parse_full_order_log_refdata(std::string(kFullOrderLogRefdataHeaderV1) + v2.substr(0, v2.rfind('\t')) + '\n');
    require(legacy.size() == 1 && legacy[0].available && !legacy[0].definition_identity.complete &&
                !legacy[0].definition_identity.instrument && !legacy[0].definition_identity.session &&
                legacy[0].session_source == row.session_source,
            "V1 remains readable without inferred omitted terms");
    auto unknown = row;
    unknown.definition_identity.complete = false;
    unknown.definition_identity.instrument->future_session_terms->lot_volume_units.reset();
    const auto missing = parse_full_order_log_refdata(witnesses + serialize_full_order_log_refdata_row(unknown));
    require(!missing[0].definition_identity.complete &&
                !missing[0].definition_identity.instrument->future_session_terms->lot_volume_units,
            "unknown order-relevant terms survive the companion as unknown");
    unknown.definition_identity.complete = true;
    require(
        refused([&] { (void)parse_full_order_log_refdata(witnesses + serialize_full_order_log_refdata_row(unknown)); }),
        "missing required fields cannot be relabelled complete");
}
static void test_cached_capture_identity(const fs::path& root, FullOrderLogCaptureOptions options) {
    const std::array<std::int32_t, 1> ids{11};
    Plaza2FullOrderLog downstream(ids);
    options.directory = root / "identity-cache";
    FullOrderLogCapture capture(options, ids, downstream);
    const auto record = [&](Plaza2ListenerEvent event) {
        require(!capture.record(event), "cached identity recording");
    };
    auto schema = tables();
    const auto open = [&] {
        record({.kind = Kind::Open, .stream_code = kFullOrderLogStreamCode, .raw_tables = schema});
    };
    open();
    record(row(schema[0], 1, 11, 100000, 1).event());
    record(row(schema[0], 2, 22, 100000, 1).event());
    const auto equivalent = schema;
    record(row(equivalent[0], 3, 11, 100000, 1).event());
    record({.kind = Kind::Close, .stream_code = kFullOrderLogStreamCode});
    // A new OPEN may move both the identity bytes and its null-map bit.
    std::swap(schema[0].fields[4].offset, schema[0].fields[10].offset);
    std::swap(schema[0].fields[4].index, schema[0].fields[10].index);
    open();
    record(row(schema[0], 4, 11, 100000, 1).event());
    record(row(schema[0], 5, 22, 100000, 1).event());
    auto null_identity = row(schema[0], 6, 22, 100000, 1);
    null_identity.nulls[null_identity.field("isin_id").index] = 1;
    record(null_identity.event());
    auto truncated = row(schema[0], 7, 22, 100000, 1);
    auto short_event = truncated.event();
    short_event.raw_payload = short_event.raw_payload.first(16);
    record(short_event);
    const std::array deals_schema{
        Plaza2RawTableBinding{.name = "deal",
                              .fields = {{.name = "isin_id", .type_token = "i4", .offset = 0, .size = 4, .index = 0}},
                              .index = 0,
                              .row_size = 4}};
    record({.kind = Kind::Open,
            .stream_code = moex::plaza2::generated::StreamCode::kFortsDealsRepl,
            .raw_tables = deals_schema});
    for (const std::int32_t isin : {11, 22}) {
        Row deal(deals_schema[0]);
        deal.set("isin_id", isin);
        auto event = deal.event();
        event.stream_code = moex::plaza2::generated::StreamCode::kFortsDealsRepl;
        record(event);
    }
    record(row(schema[0], 8, 11, 100000, 1).event()); // DEALS OPEN must not overwrite FOL offsets.
    record({.kind = Kind::Close, .stream_code = moex::plaza2::generated::StreamCode::kFortsDealsRepl});
    record({.kind = Kind::Close, .stream_code = kFullOrderLogStreamCode});
    capture.finish();
    std::size_t fol_rows{}, deal_rows{}, malformed{};
    read_full_order_log_capture(options.directory, [&](const auto& record) {
        const auto& event = record.event;
        if (event.kind != Kind::StreamData)
            return;
        if (event.stream_code == kFullOrderLogStreamCode) {
            ++fol_rows;
            if (event.raw_payload.size() == 16 ||
                (!event.raw_nulls.empty() && event.raw_nulls[event.raw_table->fields[10].index]))
                ++malformed;
        } else
            ++deal_rows;
    });
    require(
        capture.metrics().filtered == 3 && fol_rows == 6 && deal_rows == 1 && malformed == 2,
        "OPEN-cached identity filters selected instruments across reopens/streams and preserves malformed evidence");
}
static void test_backfill(const fs::path& root, FullOrderLogCaptureOptions options) {
    const auto schema = tables();
    const std::array<std::int32_t, 1> ids{11};
    Plaza2FullOrderLog book(ids, 1024, 256);
    const auto record = [](FullOrderLogCapture& capture, Plaza2ListenerEvent e) {
        e.stream_code = kFullOrderLogStreamCode;
        require(!capture.record(e), "backfill fixture recorder");
    };
    const auto frame = [&](FullOrderLogCapture& capture, std::int64_t rev, std::int64_t qty = 3) {
        record(capture, {.kind = Kind::TransactionBegin});
        record(capture, row(schema[2], 1, 11, 1234565, qty, 1, rev).event());
        record(capture, {.kind = Kind::TransactionCommit});
    };
    constexpr std::string_view composite = "p2ordbook://FORTS_ORDLOG_REPL_MATCH2;snapshot=FORTS_ORDBOOK_REPL_MATCH2";
    const auto primary_fixture = [&](std::string_view name, std::string_view service, int left_life, int right_life,
                                     bool notify_after_online = false, bool unrelated_prefix = false) {
        const auto directory = root / name;
        options.directory = directory;
        FullOrderLogCapture capture(options, ids, book);
        const auto open = [&](std::int64_t life, std::string_view pair) {
            record(capture, {.kind = Kind::Open, .text_value = pair, .raw_tables = schema});
            if (life) {
                Row info(schema[1]);
                info.set("publication_state", std::int8_t{1});
                info.set("trades_lifenum", life);
                record(capture, info.event());
            }
            record(capture, {.kind = Kind::Online});
        };
        if (unrelated_prefix) {
            open(9, "p2ordbook://FORTS_ORDLOG_REPL_MATCH1;snapshot=FORTS_ORDBOOK_REPL_MATCH1");
            record(capture, {.kind = Kind::Close});
        }
        open(left_life, service);
        frame(capture, 101);
        frame(capture, 104);
        record(capture, {.kind = Kind::TransactionBegin});
        record(capture, row(schema[2], 1, 11, 1234565, 3, 1, 105).event());
        capture.record_error(kFullOrderLogStreamCode, {.code = Plaza2ErrorCode::RuntimeCallFailed});
        open(right_life, service);
        if (notify_after_online)
            record(capture, {.kind = Kind::LifeNum, .unsigned_value = 7});
        frame(capture, 111);
        record(capture, {.kind = Kind::Close});
        capture.finish();
        return directory;
    };
    const auto original = primary_fixture("backfill-original", composite, 7, 7);
    const auto plan = plan_full_order_log_backfill(original, 2);
    require(plan.listener_settings == "p2repl://FORTS_ORDLOG_REPL_MATCH2;tables=orders_log" &&
                plan.open_settings == "mode=snapshot+online;lifenum=7;rev.orders_log=101" && plan.ordlog_lifenum == 7 &&
                plan.start.revision == 101 && plan.left.revision == 104 && plan.right.revision == 111 &&
                plan.left.commit_sequence < plan.reopen_sequence && plan.reopen_sequence < plan.right.commit_sequence,
            "plan derives generation and uses earlier durable commit, excluding interrupted frame");
    require(refused([&] { plan_full_order_log_backfill(original, 2, 8); }),
            "supplied life conflicts with recorded info");
    require(refused([&] { plan_full_order_log_backfill(original, 1); }),
            "supplied matching conflicts with recorded services");
    for (const auto [name, left, right, notify] : {std::tuple{"no-left-life", 0, 7, false},
                                                   {"no-right-life", 7, 0, false},
                                                   {"changed-life", 7, 8, false},
                                                   {"online-life", 7, 7, true}}) {
        const auto invalid = primary_fixture(name, composite, left, right, notify);
        require(refused([&] { plan_full_order_log_backfill(invalid, 2); }),
                "missing, conflicting or invalidated composite generation refused");
    }
    const auto unsuffixed =
        primary_fixture("unsuffixed", "p2ordbook://FORTS_ORDLOG_REPL;snapshot=FORTS_ORDBOOK_REPL", 7, 7);
    require(refused([&] { plan_full_order_log_backfill(unsuffixed, 2); }), "legacy unsuffixed archive refused");
    const auto unproven = primary_fixture("unproven", {}, 7, 7);
    require(refused([&] { plan_full_order_log_backfill(unproven, 2); }), "unproven legacy archive refused");
    const auto mixed = primary_fixture("mixed-history", composite, 7, 7, false, true);
    const auto opens = list_full_order_log_opens(mixed);
    require(opens.generations.size() == 3 && opens.generations.front().service_pair != composite &&
                opens.generations[1].service_pair == composite && opens.generations[2].service_pair == composite &&
                opens.truncated && opens.end_record_present,
            "list all original FOL Open sequences and exact provenance, including unrelated generations");
    const auto selected = plan_full_order_log_backfill(mixed, 2, 0, opens.generations.back().sequence);
    require(selected.capture_identity == opens.capture_identity &&
                selected.reopen_sequence == opens.generations.back().sequence,
            "explicit reopen selection checks matching provenance on its two boundaries only");
    require(refused([&] { plan_full_order_log_backfill(mixed, 2); }),
            "default selection still refuses a mismatched boundary");
    const auto primary = read_full_order_log_capture(original, [](const auto&) {}, true);
    require(primary.truncated && primary.fol_coverage.opens == 2 && primary.fol_coverage.listener_errors == 1 &&
                primary.deals_coverage.opens == 0 && primary.deals_coverage.listener_errors == 0,
            "FOL coverage remains incomplete independently from DEALS");
    for (const auto kind : {"good", "wrong-life", "different-row", "missing-right", "missing-left", "collector",
                            "wrong-request", "collector-stale"}) {
        options.directory = root / (std::string("backfill-") + kind);
        const std::string_view mode(kind);
        const bool collector = mode == "collector" || mode == "wrong-request" || mode == "collector-stale";
        options.recovery_cursor.reset();
        if (collector)
            options.recovery_cursor =
                FullOrderLogRecoveryCursor{plan.capture_identity, plan.reopen_sequence, plan.ordlog_lifenum,
                                           plan.start.revision, mode == "wrong-request" ? 3 : 2};
        {
            FullOrderLogCapture capture(options, ids, book);
            if (mode == "collector-stale")
                record(capture, {.kind = Kind::LifeNum, .unsigned_value = 8u});
            record(capture, {.kind = Kind::Open, .raw_tables = std::span(schema).subspan(2, 1)});
            if (!collector)
                record(capture, {.kind = Kind::LifeNum, .unsigned_value = mode == "wrong-life" ? 8u : 7u});
            if (mode != "missing-left")
                frame(capture, 104, mode == "different-row" ? 4 : 3);
            frame(capture, 105);
            if (mode != "missing-right")
                frame(capture, 111);
            if (!collector) {
                record(capture, {.kind = Kind::Online});
                record(capture, {.kind = Kind::Close});
            }
            capture.finish();
        }
        const auto check = [&] {
            return check_full_order_log_backfill(original, options.directory, 2, 7, plan.reopen_sequence);
        };
        if (mode == "good" || mode == "collector") {
            const auto result = check();
            require(result.recovery_capture_identity != plan.capture_identity && result.committed_rows_between == 1,
                    "distinct clean capture overlaps both committed boundaries before ONLINE");
            const auto evidence_only = [](const auto& fn) {
                try {
                    fn();
                    return false;
                } catch (const std::exception& error) {
                    return std::string_view(error.what()).find("use check-backfill") != std::string_view::npos;
                }
            };
            require(evidence_only([&] { replay_full_order_log_capture(options.directory); }),
                    "recovery evidence has explicit replay refusal");
            const auto output = root / "recovery.dbn";
            require(evidence_only([&] { export_full_order_log_dbn(options.directory, output); }) && !fs::exists(output),
                    "recovery evidence has explicit export refusal");
        } else
            require(refused(check), "unproved overlap refused");
    }
}
static void test_refdata_join(const fs::path& root, FullOrderLogCaptureOptions options) {
    namespace g = moex::plaza2::generated;
    const auto schema = tables();
    const std::array<std::int32_t, 2> ids{11, 22};
    Plaza2FullOrderLog book(ids, 1024, 256);
    options.directory = root / "refdata";
    FullOrderLogCapture capture(options, ids, book);
    FullOrderLogRefdataValue first{
        .isin_id = 11,
        .available = true,
        .isin = "TEST-FUT-11",
        .short_code = "F11",
        .min_step = "0.00005",
        .decimals = 5,
        .sess_id = 321,
        .instrument_source = {g::StreamCode::kFortsRefdataRepl, g::TableCode::kFortsRefdataReplFutSessContents, 100, 7,
                              true},
        .session_source = {g::StreamCode::kFortsRefdataRepl, g::TableCode::kFortsRefdataReplSession, 50, 7, true},
    };
    capture.record_native_refdata(*native_fixture(1), 7);
    capture.record_native_refdata(*native_fixture(2, 9), 7);
    capture.record_refdata(first);
    const auto emit = [&](Plaza2ListenerEvent event) {
        event.stream_code = kFullOrderLogStreamCode;
        require(!capture.on_plaza2_listener_event(event), "record REFDATA join fixture");
    };
    emit({.kind = Kind::Open, .raw_tables = schema});
    emit(row(schema[0], 1, 11, 1234565, 10, 1, 1).event());
    emit(row(schema[0], 2, 22, 1234500, 5, 1, 2).event());
    emit({.kind = Kind::Online});
    first.instrument_source.repl_rev = 101;
    first.min_step = "0.00010";
    capture.record_refdata(first);
    auto second = first;
    second.isin_id = 22;
    second.isin = "TEST-FUT-22";
    second.short_code = "F22";
    second.instrument_source.repl_rev = 102;
    capture.record_refdata(second);
    emit({.kind = Kind::TransactionBegin});
    emit(row(schema[2], 1, 11, 1234565, 3, 1, 3).event());
    emit({.kind = Kind::TransactionCommit});
    emit({.kind = Kind::TransactionBegin});
    emit(row(schema[2], 3, 11, 1234565, 3, 1, 4).event());
    emit({.kind = Kind::TransactionCommit});
    emit({.kind = Kind::TransactionBegin});
    emit(row(schema[2], 3, 11, 1234565, 0, 0, 5).event());
    emit({.kind = Kind::TransactionCommit});
    emit({.kind = Kind::Close});
    capture.finish();

    const auto dbn = root / "refdata.dbn";
    const auto report = export_full_order_log_dbn(options.directory, dbn);
    const auto tsv_bytes = bytes(options.directory / kFullOrderLogRefdataFilename);
    const std::string tsv(tsv_bytes.begin(), tsv_bytes.end());
    const auto rows = parse_full_order_log_refdata(tsv);
    require(rows.size() == 3 && rows[0].min_step == "0.00005" && rows[1].min_step == "0.00010" &&
                rows[1].effective_after_sequence == rows[2].effective_after_sequence,
            "sidecar retains metadata revisions and sequence ties");
    require(report.refdata_sha256 == plaza2_sha256_hex(tsv) && report.dbn_sha256 == plaza2_sha256_file(dbn) &&
                report.refdata_unjoined_records == 0 && report.metadata_suppressed_book_records == 3,
            "strict export pins DBN and capture sidecar and withholds the uncovered prefix");
    const auto companion_bytes = bytes(dbn.string() + ".refdata.json");
    const std::string companion(companion_bytes.begin(), companion_bytes.end());
    require(companion.find("\"dbn_sha256\":\"" + report.dbn_sha256 + "\"") != std::string::npos &&
                companion.find("\"capture_refdata_sha256\":\"" + report.refdata_sha256 + "\"") != std::string::npos &&
                companion.find("\"dbn_instrument_ids\":[11,22]") != std::string::npos &&
                companion.find("\"effective_after_dbn_sequence\":[0,3,3]") != std::string::npos &&
                companion.find("\"refdata_tsv\":" + text::json_quote_utf8(tsv)) != std::string::npos,
            "export companion carries exact source sidecar and causal DBN boundaries");
    const std::array<std::uint32_t, 3> effective_after{0, 3, 3};
    const auto data = bytes(dbn);
    std::size_t unjoined{}, joined{}, live_add{}, live_cancel{};
    for (std::size_t at = 128; at < data.size(); at += 56) {
        require(data.size() - at >= 56 && data[at] == 14, "join fixture record framing");
        std::uint32_t instrument{}, sequence{};
        std::memcpy(&instrument, data.data() + at + 4, sizeof instrument);
        std::memcpy(&sequence, data.data() + at + 52, sizeof sequence);
        const FullOrderLogRefdataRow* metadata = nullptr;
        for (std::size_t i = 0; i < rows.size(); ++i)
            if (static_cast<std::uint32_t>(rows[i].isin_id) == instrument && sequence > effective_after[i])
                metadata = &rows[i];
        if (metadata) {
            require(metadata->isin == (instrument == 11 ? "TEST-FUT-11" : "TEST-FUT-22") && metadata->sess_id == 321 &&
                        metadata->instrument_source.present,
                    "DBN instrument joins the effective instrument and session provenance");
            ++joined;
            std::uint64_t order_id{};
            std::memcpy(&order_id, data.data() + at + 16, sizeof order_id);
            if (order_id == 3 && !(static_cast<unsigned char>(data[at + 36]) & 32)) {
                live_add += data[at + 38] == 'A';
                live_cancel += data[at + 38] == 'C';
            }
        } else {
            require(instrument == 22 && sequence <= 6, "only startup rows can lack current REFDATA in this fixture");
            ++unjoined;
        }
    }
    require(joined > 0 && unjoined == report.refdata_unjoined_records, "as-of join never fills the earlier prefix");
    require(live_add == 1 && live_cancel == 1,
            "V2 sidecar joins the committed live Add and Cancel exactly once, not only snapshot rows");
    const auto tampered = root / "refdata-tampered";
    fs::copy(options.directory, tampered, fs::copy_options::recursive);
    std::ofstream(tampered / kFullOrderLogRefdataFilename, std::ios::app) << "tamper\n";
    const auto bad_dbn = root / "refdata-tampered.dbn";
    require(refused([&] { export_full_order_log_dbn(tampered, bad_dbn, true); }) && !fs::exists(bad_dbn) &&
                !fs::exists(bad_dbn.string() + ".refdata.json"),
            "even explicit incomplete recovery refuses a broken REFDATA pin before publication");
}
static void test_metadata_withdrawal(const fs::path& root, FullOrderLogCaptureOptions options) {
    namespace g = moex::plaza2::generated;
    for (const bool restore : {false, true}) {
        options.directory = root / (restore ? "metadata-return" : "metadata-stays-absent");
        const std::array<std::int32_t, 1> ids{11};
        const auto schema = tables();
        Plaza2FullOrderLog book(ids, 1024, 256);
        FullOrderLogCapture capture(options, ids, book);
        FullOrderLogRefdataValue metadata{
            .isin_id = 11,
            .available = true,
            .isin = "TEST-11",
            .short_code = "T11",
            .min_step = "0.00005",
            .decimals = 5,
            .sess_id = 321,
            .instrument_source = {g::StreamCode::kFortsRefdataRepl, g::TableCode::kFortsRefdataReplFutSessContents, 100,
                                  7, true},
            .session_source = {g::StreamCode::kFortsRefdataRepl, g::TableCode::kFortsRefdataReplSession, 50, 7, true},
        };
        capture.record_refdata(metadata);
        const auto emit = [&](Plaza2ListenerEvent event) {
            event.stream_code = kFullOrderLogStreamCode;
            require(!capture.on_plaza2_listener_event(event), "metadata gap fixture");
        };
        emit({.kind = Kind::Open, .raw_tables = schema});
        emit(row(schema[0], 1, 11, 1234565, 10).event());
        emit({.kind = Kind::Online});
        capture.record_refdata({.isin_id = 11});
        for (std::int64_t i = 2; i <= 24; ++i) {
            emit({.kind = Kind::TransactionBegin});
            emit(row(schema[2], i, 11, 1234565, i, 1, i).event());
            emit({.kind = Kind::TransactionCommit});
        }
        if (restore) {
            metadata.min_step = "0.00010";
            metadata.instrument_source.repl_rev = 101;
            capture.record_refdata(metadata); // Changed terms must not be backdated into the gap.
            emit({.kind = Kind::TransactionBegin});
            emit({.kind = Kind::TransactionCommit});
        }
        emit({.kind = Kind::Close});
        capture.finish();
        const auto report =
            export_full_order_log_dbn(options.directory, root / (restore ? "returned.dbn" : "absent.dbn"));
        require(report.metadata_gap_count == 1 && report.metadata_suppressed_book_records == 23,
                "exactly 23 committed gap changes retained in capture but withheld from DBN");
        const auto tsv = bytes(options.directory / kFullOrderLogRefdataFilename);
        const auto rows = parse_full_order_log_refdata(std::string(tsv.begin(), tsv.end()));
        require(rows.size() == (restore ? 3 : 2) && !rows[1].available,
                "withdrawal is not replaced or filled with future metadata");
        const auto path = root / (restore ? "returned.dbn" : "absent.dbn");
        const auto dbn = bytes(path);
        std::size_t snapshots{}, resumed_orders{}, gap_changes{};
        bool withdrawal_timestamp_checked{};
        for (std::size_t at = 128; at < dbn.size(); at += 56) {
            const auto action = dbn[at + 38];
            const auto flags = static_cast<unsigned char>(dbn[at + 36]);
            std::int64_t id{};
            std::memcpy(&id, dbn.data() + at + 16, 8);
            if (action == 'R' && (flags & 4) && snapshots == 1 && !withdrawal_timestamp_checked) {
                std::uint64_t received{};
                std::memcpy(&received, dbn.data() + at + 40, sizeof received);
                require(received == rows[1].effective_utc_ns,
                        "gap reset starts at metadata withdrawal, not the next capture callback");
                withdrawal_timestamp_checked = true;
            }
            if (action == 'R' && (flags & 32))
                ++snapshots;
            if (action == 'A' && (flags & 32) && snapshots == 2)
                ++resumed_orders;
            if (id >= 2 && id <= 24 && !(flags & 32))
                ++gap_changes;
        }
        require(withdrawal_timestamp_checked && gap_changes == 0 && snapshots == (restore ? 2 : 1) &&
                    resumed_orders == (restore ? 24 : 0),
                "resume only through complete committed snapshot, never partial hidden deltas");
        std::size_t raw_gap_adds{};
        read_full_order_log_capture(options.directory, [&](const auto& record) {
            if (record.event.kind == Kind::StreamData && record.event.raw_table->name == "orders_log")
                ++raw_gap_adds;
        });
        require(raw_gap_adds == 23, "lossless archive retains every original gap row");
    }
}
static void test_snapshot_admission_capture() {
    const auto root = fs::temp_directory_path() / ("fol_admission_" + std::to_string(::getpid()));
    require(fs::create_directory(root), "unique admission fixture");
    const auto schema = tables();
    const std::array<std::int32_t, 1> ids{11};
    for (unsigned mode = 0; mode < 6; ++mode) {
        Plaza2FullOrderLog live(ids), replay(ids);
        FullOrderLogCaptureOptions options;
        options.directory = root / std::to_string(mode);
        options.min_free_bytes = 0;
        FullOrderLogCapture capture(options, ids, live);
        auto send = [&](Plaza2ListenerEvent e) {
            e.stream_code = kFullOrderLogStreamCode;
            require(!capture.on_plaza2_listener_event(e), "admission fixture live event");
        };
        send({.kind = Kind::Open, .raw_tables = schema});
        for (unsigned table = 0; table < 2; ++table)
            send({.kind = Kind::ClearDeleted,
                  .signed_value = INT64_MAX,
                  .table_index = table,
                  .raw_table = &schema[table]});
        if (mode == 2)
            send({.kind = Kind::TransactionBegin});
        if (mode != 3 && mode != 4)
            send(row(schema[0], 999, mode == 1 ? 11 : 22, 1234567, 10).event());
        if (mode == 2)
            send({.kind = Kind::TransactionCommit});
        if (mode != 4) {
            send({.kind = Kind::TransactionBegin});
            send(row(schema[2], 1, 11, 1234567, 3, 1, 2).event());
            send({.kind = Kind::TransactionCommit});
        }
        require(!live.valid(), "pre ONLINE commit remains hidden");
        if (mode == 5)
            send({.kind = Kind::Close});
        else {
            send({.kind = Kind::Online});
            send({.kind = Kind::TransactionBegin});
            send({.kind = Kind::TransactionCommit});
        }
        capture.finish();
        unsigned markers = 0, unrelated_rows = 0;
        read_full_order_log_capture(options.directory, [&](const auto& r) {
            markers += r.event.kind == Kind::SnapshotAdmission;
            unrelated_rows += r.event.kind == Kind::StreamData && r.event.raw_table->name == "orders";
            require(!replay.on_plaza2_listener_event(r.event), "admission fixture replay event");
        });
        require(markers == (mode == 0 || mode == 2 || mode == 5 ? 1u : 0u),
                "bounded explicit witness only when filtered");
        require(unrelated_rows == (mode == 1 ? 1u : 0u), "no unrelated instrument payload retained");
        require(live.valid() == replay.valid() && live.epoch() == replay.epoch() &&
                    live.revision(11) == replay.revision(11) && live.levels(11, true) == replay.levels(11, true) &&
                    live.levels(11, false) == replay.levels(11, false),
                "live/replay exact admission equivalence");
        require(live.valid() == (mode != 3 && mode != 5), "absent snapshot evidence is not invented");
        if (mode == 0) {
            auto error = replay.on_plaza2_listener_event({.kind = Kind::SnapshotAdmission,
                                                          .stream_code = kFullOrderLogStreamCode,
                                                          .unsigned_value = 1,
                                                          .raw_table = &schema[0]});
            require(bool(error), "post ONLINE admission refused");
        }
    }
    fs::remove_all(root);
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
        require(full_order_log_clearing_republish(before, after), "clearing plus native padding");
        before.columns.push_back({"step_price", "i4", "01000000"});
        after.columns.push_back({"step_price", "i4", "02000000"});
        require(!full_order_log_clearing_republish(before, after), "mixed trading term and clearing change");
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
        require(full_order_log_clearing_republish(before, after), "clearing plus native padding");
        before.columns.push_back({"step_price", "i4", "01000000"});
        after.columns.push_back({"step_price", "i4", "02000000"});
        require(!full_order_log_clearing_republish(before, after), "mixed trading term and clearing change");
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
        require(full_order_log_clearing_republish(before, after), "clearing plus native padding");
        before.columns.push_back({"step_price", "i4", "01000000"});
        after.columns.push_back({"step_price", "i4", "02000000"});
        require(!full_order_log_clearing_republish(before, after), "mixed trading term and clearing change");
    }
}

int main() {
    try {
        clearing_republication_fixtures();
        test_snapshot_admission_capture();
        test_complete_refdata_terms();
        test_native_refdata_digest();
        const auto root = fs::temp_directory_path() / ("fol_capture_" + std::to_string(::getpid()));
        require(fs::create_directory(root), "unique capture test root");
        const auto schema = tables();
        const std::array heartbeat_schema{schema[0], schema[1], schema[2], schema[3], heartbeat_table()};
        std::array<std::int32_t, 1> ids{11};
        Plaza2FullOrderLog book(ids, 1024, 256);
        FullOrderLogCaptureOptions o;
        o.directory = root / "good";
        // Keep this functional fixture within the bounded queue even if CI delays the disk worker.
        o.block_bytes = 8192;
        o.queue_blocks = 64;
        o.segment_bytes = 16384;
        o.max_bytes = 4 << 20;
        o.min_free_bytes = 0;
        o.flush_interval = std::chrono::milliseconds(1);
        o.sync_interval = std::chrono::milliseconds(1);
        std::vector<std::vector<std::byte>> expected;
        std::vector<std::vector<std::uint8_t>> nulls;
        FullOrderLogCapture capture(o, ids, book);
        const auto send = [&](Plaza2ListenerEvent e) {
            e.stream_code = kFullOrderLogStreamCode;
            if (const auto error = capture.on_plaza2_listener_event(e); error)
                throw std::runtime_error("capture callback kind=" + std::to_string(static_cast<unsigned>(e.kind)) +
                                         " table=" + (e.raw_table ? e.raw_table->name : "none") + ": " + error.message);
        };
        send({.kind = Kind::Open, .raw_tables = heartbeat_schema});
        const auto selected = [&](const Row& r) {
            expected.emplace_back(r.event().raw_payload.begin(), r.event().raw_payload.end());
            nulls.push_back(r.nulls);
            send(r.event());
        };
        selected(row(schema[0], 1, 11, 1234567, 10)); // Unframed snapshot stays hidden.
        send(row(schema[0], 999, 22, 1234567, 10).event());
        // An excluded add is still recorded in full before book filtering.
        selected(row(schema[0], 2, 11, 1234567, 5, 1, 2, 0x2));
        require(!book.valid(), "snapshot hidden while recording");
        const auto flush_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (capture.metrics().stored_bytes <= 32 && std::chrono::steady_clock::now() < flush_deadline) {
            capture.poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        require(capture.metrics().stored_bytes > 32, "quiet partial block flush reaches disk worker");
        send({.kind = Kind::Online});
        require(book.valid(), "snapshot commits at ONLINE");
        const auto snapshot_revision = book.revision(11);
        Row heartbeat(heartbeat_schema.back());
        heartbeat.set("replID", std::int64_t{1});
        heartbeat.set("replRev", std::int64_t{3});
        heartbeat.set("server_time", moex::plaza2::public_wire::Time{.year = 2026, .month = 11, .day = 6});
        send({.kind = Kind::TransactionBegin});
        selected(heartbeat);
        send({.kind = Kind::TransactionCommit});
        require(book.order_count() == 1 && book.levels(11, true).at(1234567) == 10 &&
                    book.revision(11) == snapshot_revision,
                "heartbeat commits without changing captured book state");
        for (int i = 0; i < 1000; ++i) {
            send({.kind = Kind::TransactionBegin});
            selected(row(schema[2], 1, 11, 1234567, 3 + i % 2, 1, 10 + i));
            send({.kind = Kind::TransactionCommit});
        }
        send({.kind = Kind::Close});
        capture.finish();
        const auto m = capture.metrics();
        require(!m.failed && m.filtered == 1 && m.syncs > 0, "capture drained and synced without drops");
        std::size_t seen{}, seen_heartbeats{};
        auto summary = read_full_order_log_capture(o.directory, [&](const auto& r) {
            if (r.event.kind == Kind::StreamData) {
                require(seen < expected.size() && std::equal(r.event.raw_payload.begin(), r.event.raw_payload.end(),
                                                             expected[seen].begin(), expected[seen].end()),
                        "full row bytes preserved");
                require(std::equal(r.event.raw_nulls.begin(), r.event.raw_nulls.end(), nulls[seen].begin(),
                                   nulls[seen].end()),
                        "null maps preserved");
                if (r.event.raw_table->name == "heartbeat")
                    ++seen_heartbeats;
                ++seen;
            }
        });
        require(seen == expected.size() && seen_heartbeats == 1, "all selected, excluded and heartbeat rows present");
        const auto replay = replay_full_order_log_capture(o.directory);
        require(replay.valid_commits == 1002 && replay.last_valid_order_count == 1,
                "replay uses exact book rules and committed visibility");
        const auto dbn = root / "orders.dbn";
        const auto exported = export_full_order_log_dbn(o.directory, dbn);
        require(exported.valid_commits == 1002 && exported.trade_prints == 0,
                "DBN export sees the heartbeat commit without creating a trade");
        require(exported.refdata_sha256.empty() && !fs::exists(dbn.string() + ".refdata.json"),
                "legacy capture exports without an invented sidecar");
        test_refdata_join(root, o);
        test_metadata_withdrawal(root, o);
        test_backfill(root, o);
        test_cached_capture_identity(root, o);
        auto data = bytes(dbn);
        require(data.size() > 128 && std::string_view(data.data(), 4) == std::string_view("DBN\3", 4) &&
                    (data.size() - 128) % 56 == 0,
                "DBN framing");
        require(refused([&] { export_full_order_log_dbn(o.directory, dbn); }), "export refuses overwrite");
        // Check independent wire semantics: initial snapshot, absolute M quantities, C removes, R withdraws.
        std::map<std::uint64_t, std::uint32_t> orders;
        bool modify{};
        std::uint32_t sequence{};
        const auto scalar = [&]<class T>(std::size_t at) {
            T v;
            std::memcpy(&v, data.data() + at, sizeof v);
            return v;
        };
        for (std::size_t at = 128; at < data.size(); at += 56) {
            require(static_cast<unsigned char>(data[at]) == 14 && static_cast<unsigned char>(data[at + 1]) == 0xa0 &&
                        scalar.template operator()<std::uint32_t>(at + 52) == ++sequence,
                    "DBN record sequence");
            const auto id = scalar.template operator()<std::uint64_t>(at + 16);
            const auto size = scalar.template operator()<std::uint32_t>(at + 32);
            const auto action = data[at + 38];
            if (action == 'R')
                orders.clear();
            else if (action == 'A')
                orders[id] = size;
            else if (action == 'M') {
                require(orders.contains(id), "modify known order");
                orders[id] = size;
                modify = true;
            } else if (action == 'C')
                orders.erase(id);
            else
                require(false, "no fabricated trade events");
        }
        require(modify && orders.empty(), "DBN quantities and close withdrawal");
        for (const auto mode : {"truncated", "corrupted", "missing"}) {
            auto dest = root / mode;
            fs::copy(o.directory, dest, fs::copy_options::recursive);
            std::vector<fs::path> segments;
            for (const auto& p : fs::directory_iterator(dest))
                if (p.path().extension() == ".folz")
                    segments.push_back(p.path());
            std::sort(segments.begin(), segments.end());
            require(segments.size() > 1, "rotation exercised");
            if (std::string_view(mode) == "missing")
                fs::remove(segments.front());
            else if (std::string_view(mode) == "truncated")
                fs::resize_file(segments.back(), fs::file_size(segments.back()) - 1);
            else {
                std::fstream file(segments.front(), std::ios::in | std::ios::out | std::ios::binary);
                constexpr std::streamoff first_compressed_byte = 32 + 32; // File header and first chunk header.
                file.seekg(first_compressed_byte);
                const int byte = file.get();
                require(byte != std::char_traits<char>::eof(), "read first compressed payload byte");
                file.seekp(first_compressed_byte);
                file.put(static_cast<char>(byte ^ 1));
                file.seekg(first_compressed_byte);
                require(file.get() == (byte ^ 1), "verify compressed payload changed");
            }
            require(refused([&] { replay_full_order_log_capture(dest); }), "damaged capture rejected");
            require(refused([&] { export_full_order_log_dbn(dest, root / (std::string(mode) + ".dbn")); }) &&
                        !fs::exists(root / (std::string(mode) + ".dbn")),
                    "damaged export not published");
        }
        {
            auto recover = o;
            recover.directory = root / "reopen";
            Plaza2FullOrderLog b(ids);
            FullOrderLogCapture c(recover, ids, b);
            const auto emit = [&](Plaza2ListenerEvent e) {
                e.stream_code = kFullOrderLogStreamCode;
                require(!c.on_plaza2_listener_event(e), "recovery callback");
            };
            emit({.kind = Kind::Open, .raw_tables = schema});
            emit(row(schema[0], 1, 11, 1234567, 10).event());
            emit({.kind = Kind::Online});
            c.on_plaza2_listener_error({.code = Plaza2ErrorCode::CallbackFailed,
                                        .runtime_code = 0xA006,
                                        .message = "offline listener timeout"});
            emit({.kind = Kind::Open, .raw_tables = schema});
            emit(row(schema[0], 2, 11, 1234567, 7).event());
            emit({.kind = Kind::Online});
            c.finish();
            require(refused([&] { replay_full_order_log_capture(recover.directory); }), "strict error marker refused");
            const auto replay = replay_full_order_log_capture(recover.directory, true);
            require(replay.truncated && replay.listener_errors == 1 && replay.valid_commits == 2 &&
                        replay.last_valid_order_count == 1 && replay.last_good_sequence > 0 &&
                        replay.end_status == FullOrderLogCaptureEndStatus::Clean && replay.host_status == 0,
                    "explicit recovery replays fresh snapshot after error");
            const auto out = root / "reopen.dbn";
            export_full_order_log_dbn(recover.directory, out, true);
            const auto v = bytes(out);
            unsigned snapshots{}, bad_resets{};
            for (std::size_t at = 128; at < v.size(); at += 56) {
                if (v[at + 38] == 'R' && (static_cast<unsigned char>(v[at + 36]) & 4))
                    ++bad_resets;
                if (v[at + 38] == 'A' && (static_cast<unsigned char>(v[at + 36]) & 32))
                    ++snapshots;
            }
            require(snapshots == 2 && bad_resets >= 1, "error withdraws DBN then exports fresh snapshot");
        }
        {
            // A complete nonzero host stop carries status, rather than masquerading as a crash.
            auto bad = o;
            bad.directory = root / "host-nonzero";
            Plaza2FullOrderLog b(ids);
            FullOrderLogCapture c(bad, ids, b);
            require(!c.on_plaza2_listener_event(
                        {.kind = Kind::Open, .stream_code = kFullOrderLogStreamCode, .raw_tables = schema}),
                    "nonzero OPEN");
            c.finish(FullOrderLogCaptureEndStatus::HostNonzero, 7);
            const auto result = read_full_order_log_capture(bad.directory, [](const auto&) {}, true);
            require(result.truncated && result.host_status == 7 &&
                        result.end_status == FullOrderLogCaptureEndStatus::HostNonzero,
                    "nonzero status preserved");
            require(refused([&] { replay_full_order_log_capture(bad.directory); }), "strict rejects host-nonzero");
        }
        {
            // Stop at the verified chunk boundary; no staged half-transaction is exported.
            auto cut = o;
            cut.directory = root / "prefix";
            Plaza2FullOrderLog b(ids);
            {
                FullOrderLogCapture c(cut, ids, b);
                const auto emit = [&](Plaza2ListenerEvent e) {
                    e.stream_code = kFullOrderLogStreamCode;
                    require(!c.on_plaza2_listener_event(e), "prefix callback");
                };
                emit({.kind = Kind::Open, .raw_tables = schema});
                emit(row(schema[0], 1, 11, 1234567, 10).event());
                emit({.kind = Kind::Online});
                std::this_thread::sleep_for(std::chrono::milliseconds(3));
                c.poll();
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                emit({.kind = Kind::TransactionBegin});
                emit(row(schema[2], 1, 11, 1234567, 3, 1, 100).event());
                // Destructor drains complete bytes, but deliberately no clean end/commit.
            }
            require(refused([&] { replay_full_order_log_capture(cut.directory); }), "strict missing end");
            const auto summary = replay_full_order_log_capture(cut.directory, true);
            require(summary.truncated && summary.valid_commits == 1 && summary.last_good_sequence > 1,
                    "incomplete replay exposes committed prefix only");
            const auto out = root / "prefix.dbn";
            export_full_order_log_dbn(cut.directory, out, true);
            const auto data = bytes(out);
            require(data[data.size() - 56 + 38] == 'R' && (static_cast<unsigned char>(data[data.size() - 56 + 36]) & 4),
                    "truncated export withdraws book");
            std::vector<fs::path> segments;
            for (const auto& p : fs::directory_iterator(cut.directory))
                if (p.path().extension() == ".folz")
                    segments.push_back(p.path());
            std::sort(segments.begin(), segments.end());
            fs::resize_file(segments.back(), fs::file_size(segments.back()) - 1);
            const auto recovered = replay_full_order_log_capture(cut.directory, true);
            require(recovered.truncated && recovered.last_good_sequence < summary.last_good_sequence &&
                        recovered.valid_commits == 1,
                    "damaged final chunk entirely ignored");
        }
        {
            auto bad = o;
            bad.directory = root / "invalid-row";
            Plaza2FullOrderLog b(ids);
            FullOrderLogCapture c(bad, ids, b);
            require(!c.on_plaza2_listener_event(
                        {.kind = Kind::Open, .stream_code = kFullOrderLogStreamCode, .raw_tables = schema}),
                    "bad fixture open");
            require(!c.on_plaza2_listener_event({.kind = Kind::Online, .stream_code = kFullOrderLogStreamCode}),
                    "empty ONLINE");
            auto bad_row = row(schema[2], 1, 11, 100, 1);
            auto r = bad_row.event();
            require(static_cast<bool>(c.on_plaza2_listener_event(r)), "unframed post-ONLINE row refused");
            c.finish();
            require(refused([&] { replay_full_order_log_capture(bad.directory); }),
                    "validation-failed capture not passed off as valid replay");
            require(refused([&] { replay_full_order_log_capture(bad.directory, true); }),
                    "allow-incomplete does not relax row validation");
        }
        {
            auto bad = o;
            bad.directory = root / "aborted";
            {
                Plaza2FullOrderLog b(ids);
                FullOrderLogCapture c(bad, ids, b);
                require(!c.on_plaza2_listener_event(
                            {.kind = Kind::Open, .stream_code = kFullOrderLogStreamCode, .raw_tables = schema}),
                        "aborted open");
            }
            require(refused([&] { replay_full_order_log_capture(bad.directory); }), "missing clean end refused");
        }
        {
            auto bad = o;
            bad.directory = root / "space";
            bad.min_free_bytes = UINT64_MAX;
            Plaza2FullOrderLog b(ids);
            require(refused([&] { FullOrderLogCapture c(bad, ids, b); }), "disk reserve refused before host start");
        }

        {
            auto small = o;
            small.directory = root / "queue-overflow";
            small.queue_blocks = 2;
            small.block_bytes = 4096;
            std::latch allow_drain(1);
            small.before_worker_drain = [&] { allow_drain.wait(); };
            Plaza2FullOrderLog downstream(ids);
            FullOrderLogCapture capture(small, ids, downstream);
            Plaza2Error error;
            for (unsigned n = 0; n < 200 && !error; ++n)
                error = capture.record({.kind = Kind::TransactionBegin, .stream_code = kFullOrderLogStreamCode});
            allow_drain.count_down();
            require(error.code == Plaza2ErrorCode::CallbackFailed &&
                        error.message == "FullOrderLog capture queue full" && capture.metrics().failed &&
                        capture.needs_fresh_snapshot(),
                    "queue overflow must fail closed with its specific error");
            require(refused([&] { capture.finish(); }), "overflowed capture cannot finish cleanly");
            require(refused([&] { replay_full_order_log_capture(small.directory); }),
                    "strict replay refuses the overflowed capture");
        }
        // Exercise final partial-block publication while the worker is starting/idle.
        for (unsigned trial = 0; trial < 100; ++trial) {
            auto small = o;
            small.directory = root / ("close-" + std::to_string(trial));
            small.queue_blocks = 2;
            FullOrderLogCapture closing(small, ids, book);
            require(!closing.on_plaza2_listener_event(
                        {.kind = Kind::Open, .stream_code = kFullOrderLogStreamCode, .raw_tables = schema}),
                    "close-race OPEN");
            require(!closing.on_plaza2_listener_event({.kind = Kind::Online, .stream_code = kFullOrderLogStreamCode}),
                    "close-race ONLINE");
            require(!closing.on_plaza2_listener_event({.kind = Kind::Close, .stream_code = kFullOrderLogStreamCode}),
                    "close-race Close");
            std::this_thread::yield();
            closing.finish();
            const auto checked = read_full_order_log_capture(small.directory, [](const auto&) {});
            require(checked.records == 3 && closing.metrics().records == 5, "final block including end marker drained");
        }
        require(refused([&] { FullOrderLogCapture duplicate(o, ids, book); }), "cannot overwrite existing capture");
        std::cout << "capture bytes/filter/quiet flush/rotation/sync/replay/DBN/corruption/failure checks passed at "
                  << root << '\n';
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
