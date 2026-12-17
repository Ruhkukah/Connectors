#include "plaza2_runtime_test_support.hpp"
#include "fake_cgate_control.hpp"
#include "fixtures/server_schema.hpp"
#include "fixtures/server_schema_912.hpp"
#include "moex/plaza2/cgate/plaza2_private_state_bridge.hpp"
#include "moex/plaza2/cgate/plaza2_replication_tables.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>

using namespace moex::plaza2;
using namespace cgate;
using test::require;
struct IgnoreRows final : Plaza2ListenerEventHandler {
    Plaza2Error on_plaza2_listener_event(const Plaza2ListenerEvent&) override {
        return {};
    }
};

static void require_committed_native_refdata() {
    using enum generated::TableCode;
    constexpr auto table_code = kFortsRefdataReplFutSessContents;
    constexpr auto stream = generated::StreamCode::kFortsRefdataRepl;
    using K = Plaza2ListenerEventKind;
    private_state::Plaza2PrivateStateProjector projector;
    Plaza2PrivateStateBridge bridge(projector);
    std::vector<std::int64_t> revisions;
    bridge.require_full_order_log_refdata(true, std::array<std::int64_t, 1>{111}, [&](const auto& row, auto life) {
        require(life == 12, "native row committed in its generation");
        revisions.push_back(row.repl_rev);
    });
    require(!bridge.reset(std::array{stream}) && !bridge.begin_run(), "native row bridge");
    const auto event = [&](K kind, std::uint64_t number = 0) {
        require(!bridge.on_plaza2_listener_event({.kind = kind, .stream_code = stream, .unsigned_value = number}),
                "native row control");
    };
    event(K::LifeNum, 12);
    Plaza2RawTableBinding t{.name = "fut_sess_contents",
                            .fields = {{"replID", "i8", 0, 8, 0},
                                       {"replRev", "i8", 8, 8, 1},
                                       {"replAct", "i8", 16, 8, 2},
                                       {"sess_id", "i4", 24, 4, 3},
                                       {"isin_id", "i4", 28, 4, 4},
                                       {"sort_order", "i4", 32, 4, 5}},
                            .row_size = 36};
    const auto data = [&](std::int64_t rev, int isin, std::int64_t physical = 13, std::int64_t act = 0,
                          bool sparse = false) {
        std::array<std::byte, 36> payload{};
        const auto put = [&](auto value, auto at) { std::memcpy(payload.data() + at, &value, sizeof value); };
        put(physical, 0);
        put(act, 16);
        put(rev, 8);
        put(std::int32_t{sparse ? 0 : 100}, 24);
        put(std::int32_t{isin}, 28);
        put(std::int32_t{31}, 32);
        std::array<std::uint8_t, 6> nulls{};
        nulls[3] = nulls[4] = sparse;
        require(!bridge.on_plaza2_listener_event({.kind = K::StreamData,
                                                  .stream_code = stream,
                                                  .table_code = table_code,
                                                  .raw_payload = payload,
                                                  .signed_value = rev,
                                                  .raw_nulls = nulls,
                                                  .raw_table = &t}),
                "admit selected REFDATA row");
    };
    const private_state::SourceRowProvenance source{stream, table_code, 2, 12, true};
    event(K::TransactionBegin);
    data(1, 111);
    data(2, 111);
    data(3, 222, 113);
    require(revisions.empty() && !bridge.native_row(111, 100, source), "uncommitted source bytes stay private");
    event(K::TransactionCommit);
    auto committed = bridge.native_row(111, 100, source);
    require(revisions == std::vector<std::int64_t>{1, 2} && committed && !bridge.native_row(111, 101, source) &&
                !bridge.native_row(222, 100, source),
            "all selected rows emitted at commit and lookup bound to current source");
    require(encode_full_order_log_native_row(*committed).find("sort_order:i4:0:1f000000") != std::string::npos,
            "source bytes outlive the native callback");
    auto replacement = source;
    replacement.repl_rev = 4;
    event(K::TransactionBegin);
    data(4, 111, 14);        // Replaces physical ID 13 for this natural key.
    data(5, 111, 13, 1);     // Supplied ISIN identifies evidence, but the ID is already retired.
    data(6, 0, 13, 1, true); // Unattributable sparse tombstone.
    event(K::TransactionCommit);
    require(bridge.native_row(111, 100, replacement) && revisions == std::vector<std::int64_t>{1, 2, 4, 5},
            "old explicit/sparse tombstones preserve the replacement proof");
    event(K::TransactionBegin);
    data(7, 111, 15);
    data(8, 0, 15, 1, true); // Physical owner is itself staged in this transaction.
    event(K::TransactionCommit);
    require(revisions == std::vector<std::int64_t>{1, 2, 4, 5, 7, 8} && !bridge.native_row(111, 100, replacement),
            "current sparse tombstone delivered from its physical binding and retires only that owner");
    event(K::TransactionBegin);
    data(4, 111);
    event(K::Close);
    require(revisions.size() == 6 && !bridge.native_row(111, 100, source),
            "close discards pending and current native proof");
}
static void require_full_order_log_layout_coverage() {
    using enum generated::TableCode;
    std::vector<Plaza2RawTableBinding> tables;
    for (const auto code : {kFortsRefdataReplSession, kFortsRefdataReplFutInstruments, kFortsRefdataReplFutSessContents,
                            kFortsRefdataReplFutVcb, kFortsRefdataReplInstr2matchingMap,
                            kFortsSessionstateReplSessionState, kFortsInstrumentstateReplInstrumentState}) {
        const auto* descriptor = generated::FindTableByCode(code);
        auto& table = tables.emplace_back();
        table.name = descriptor->table_name;
        for (const auto& field : test::server_schema_fields(code))
            table.fields.push_back(
                {.name = std::string(field.field_name), .type_token = std::string(field.type_token)});
        require(full_order_log_definition_table_layout_known(table), "captured 9.9 complete layout must be known");
        auto unknown = table;
        unknown.fields.push_back({.name = "unknown_new_term", .type_token = "i4"});
        require(!full_order_log_definition_table_layout_known(unknown),
                "unknown added native column must disable exception");
        unknown = table;
        unknown.fields.back().type_token = "unknown_type";
        require(!full_order_log_definition_table_layout_known(unknown), "unknown native type must disable exception");
        unknown = table;
        unknown.fields.pop_back();
        require(!full_order_log_definition_table_layout_known(unknown), "missing native column must disable exception");
        std::reverse(table.fields.begin(), table.fields.end());
        require(full_order_log_definition_table_layout_known(table),
                "column order is negotiated, not semantic identity");
    }
    Plaza2RawTableBinding modern{.name = "fut_sess_contents"};
    for (const auto& field : test::spectra912_future_session_schema())
        modern.fields.push_back({.name = std::string(field.field_name), .type_token = std::string(field.type_token)});
    require(full_order_log_definition_table_layout_known(modern), "reviewed full 9.12 future-session layout is known");
    auto captured_session = modern;
    captured_session.fields.push_back({.name = "old_step_price", .type_token = "d16.5"});
    captured_session.fields.push_back({.name = "sort_order", .type_token = "i4"});
    auto captured_instrument = *std::ranges::find(tables, "fut_instruments", &Plaza2RawTableBinding::name);
    std::erase_if(captured_instrument.fields, [](const auto& field) { return field.name == "settlement_price_open"; });
    captured_instrument.fields.push_back({.name = "xlot_volume", .type_token = "d16.8"});
    require(captured_session.fields.size() == 50 && captured_instrument.fields.size() == 33 &&
                full_order_log_definition_table_layout_known(captured_session) &&
                full_order_log_definition_table_layout_known(captured_instrument),
            "both negotiated 9.12 server variants");
    captured_session.fields.back().type_token = "i8";
    require(!full_order_log_definition_table_layout_known(captured_session),
            "one changed unprojected 9.12 type stays unknown");
    private_state::Plaza2PrivateStateProjector projector;
    Plaza2PrivateStateBridge bridge(projector);
    const std::array streams{generated::StreamCode::kFortsRefdataRepl, generated::StreamCode::kFortsSessionstateRepl,
                             generated::StreamCode::kFortsInstrumentstateRepl};
    require(!bridge.reset(streams) && !bridge.begin_run(), "coverage bridge reset");
    bridge.require_full_order_log_refdata(true);
    require(!bridge.full_order_log_definition_layout_known(), "no layout knowledge before OPEN");
    for (const auto stream : streams)
        require(!bridge.on_plaza2_listener_event(
                    {.kind = Plaza2ListenerEventKind::Open, .stream_code = stream, .raw_tables = tables}),
                "known layout OPEN");
    require(bridge.full_order_log_definition_layout_known(), "all current negotiated definition layouts known");
    require(!bridge.on_plaza2_listener_event(
                {.kind = Plaza2ListenerEventKind::TransactionBegin, .stream_code = streams[0]}),
            "coverage transaction begin");
    std::vector<Plaza2DecodedFieldValue> fields;
    for (const auto& field : generated::FieldsForTable(kFortsRefdataReplSession))
        fields.push_back({.field_code = field.field_code, .kind = Plaza2DecodedValueKind::SignedInteger});
    fields.back().kind = Plaza2DecodedValueKind::None;
    require(!bridge.on_plaza2_listener_event({.kind = Plaza2ListenerEventKind::StreamData,
                                              .stream_code = streams[0],
                                              .table_code = kFortsRefdataReplSession,
                                              .fields = fields}),
            "missing row value does not change existing projection contract");
    require(!bridge.full_order_log_definition_layout_known(), "null/unrecorded session field disables exception");
    for (const auto stream : streams)
        require(!bridge.on_plaza2_listener_event(
                    {.kind = Plaza2ListenerEventKind::Open, .stream_code = stream, .raw_tables = tables}),
                "restore known layout");
    fields.clear();
    for (const auto& field : generated::FieldsForTable(kFortsRefdataReplFutSessContents))
        fields.push_back({.field_code = field.field_code, .kind = Plaza2DecodedValueKind::SignedInteger});
    require(!bridge.on_plaza2_listener_event({.kind = Plaza2ListenerEventKind::StreamData,
                                              .stream_code = streams[0],
                                              .table_code = kFortsRefdataReplFutSessContents,
                                              .fields = fields,
                                              .raw_table = &modern}),
            "retain normal projection of missing optional xlot");
    require(!bridge.full_order_log_definition_layout_known(),
            "null negotiated fractional lot cannot be hidden by legacy integer fallback");
    const std::array<std::byte, 10> empty_time{};
    for (const auto nanoseconds : {1000000000ULL, 1001000000ULL, 0ULL}) {
        for (const auto stream : streams)
            require(!bridge.on_plaza2_listener_event(
                        {.kind = Plaza2ListenerEventKind::Open, .stream_code = stream, .raw_tables = tables}),
                    "restore timestamp coverage layout");
        fields.clear();
        for (const auto& field : generated::FieldsForTable(kFortsRefdataReplSession)) {
            auto& decoded = fields.emplace_back();
            decoded.field_code = field.field_code;
            decoded.kind = Plaza2DecodedValueKind::SignedInteger;
            if (field.value_class == generated::ValueClass::kTimestamp) {
                decoded.kind = Plaza2DecodedValueKind::Timestamp;
                decoded.raw_value = empty_time;
            }
            if (field.field_name == "begin") {
                decoded.unsigned_value = 1;
                decoded.timestamp_ns = nanoseconds;
            }
        }
        require(!bridge.on_plaza2_listener_event({.kind = Plaza2ListenerEventKind::StreamData,
                                                  .stream_code = streams[0],
                                                  .table_code = kFortsRefdataReplSession,
                                                  .fields = fields}),
                "retain normal timestamp projection");
        require(bridge.full_order_log_definition_layout_known() == (nanoseconds == 1000000000ULL),
                "fractional or unproven timestamp precision disables session revision exception");
    }
    for (const auto flag : {"eve_on", "mon_on"})
        for (const auto boolean : {0, 1, 2, -1}) {
            for (const auto stream : streams)
                require(!bridge.on_plaza2_listener_event(
                            {.kind = Plaza2ListenerEventKind::Open, .stream_code = stream, .raw_tables = tables}),
                        "restore boolean coverage layout");
            fields.clear();
            for (const auto& field : generated::FieldsForTable(kFortsRefdataReplSession)) {
                auto& decoded = fields.emplace_back();
                decoded.field_code = field.field_code;
                decoded.kind = Plaza2DecodedValueKind::SignedInteger;
                if (field.value_class == generated::ValueClass::kTimestamp) {
                    decoded.kind = Plaza2DecodedValueKind::Timestamp;
                    decoded.unsigned_value = 1;
                    decoded.timestamp_ns = 1000000000ULL;
                }
                if (field.field_name == flag)
                    decoded.signed_value = boolean;
            }
            require(!bridge.on_plaza2_listener_event({.kind = Plaza2ListenerEventKind::StreamData,
                                                      .stream_code = streams[0],
                                                      .table_code = kFortsRefdataReplSession,
                                                      .fields = fields}),
                    "retain normal boolean projection");
            require(bridge.full_order_log_definition_layout_known() == (boolean == 0 || boolean == 1),
                    "unknown boolean encoding cannot collapse into unchanged projected session terms");
        }
}

// Exercise the negotiated CG_MSG_OPEN descriptor and real row-byte decoder before
// projecting the committed terms. 9.12 changes offsets as well as removing a field.
struct RefdataProjection final : Plaza2ListenerEventHandler {
    private_state::Plaza2PrivateStateProjector projector;
    Plaza2PrivateStateBridge bridge{projector};
    bool opened{}, online{}, session_row{}, instrument_xlot{}, uncommitted_hidden{};
    std::size_t row_size{};

    RefdataProjection() {
        const std::array streams{generated::StreamCode::kFortsRefdataRepl};
        require(!bridge.reset(streams) && !bridge.begin_run(), "reset REFDATA bridge");
    }

    Plaza2Error on_plaza2_listener_event(const Plaza2ListenerEvent& event) override {
        opened |= event.kind == Plaza2ListenerEventKind::Open;
        online |= event.kind == Plaza2ListenerEventKind::Online;
        const auto result = bridge.on_plaza2_listener_event(event);
        if (event.kind == Plaza2ListenerEventKind::StreamData &&
            event.table_code == generated::TableCode::kFortsRefdataReplFutInstruments) {
            instrument_xlot = std::any_of(event.fields.begin(), event.fields.end(), [](const auto& field) {
                return field.field_code == generated::FieldCode::kFortsRefdataReplFutInstrumentsXlotVolume;
            });
        }
        if (event.kind == Plaza2ListenerEventKind::StreamData &&
            event.table_code == generated::TableCode::kFortsRefdataReplFutSessContents) {
            session_row = true;
            row_size = event.raw_payload.size();
            uncommitted_hidden = !projector.find_future_session_terms(1001).has_value();
            require(std::none_of(event.fields.begin(), event.fields.end(),
                                 [](const auto& field) {
                                     return field.field_code == static_cast<generated::FieldCode>(0x8453894Eu);
                                 }),
                    "unused settlement_price_open was decoded as a consumed field");
        }
        return result;
    }
};

static void require_refdata_projection(Plaza2Connection& connection, const test::fake::Control& fake, bool spectra912,
                                       generated::FieldCode unused_mutation = {}, std::string_view unused_type = {},
                                       std::int32_t legacy_lot = 1, std::string_view extended_lot = "1",
                                       std::optional<std::int64_t> expected_lot = 100'000'000) {
    test::fake::Scenario scenario;
    scenario.spectra912_refdata_schema = spectra912;
    scenario.refdata_legacy_lot_volume = legacy_lot;
    scenario.refdata_xlot_volume = extended_lot;
    scenario.mutated_schema_field = unused_mutation;
    scenario.omit_schema_field = unused_mutation != generated::FieldCode{} && unused_type.empty();
    scenario.schema_field_type = unused_type;
    fake.configure(scenario);
    RefdataProjection handler;
    Plaza2Listener listener;
    require(!listener.create(connection, generated::StreamCode::kFortsRefdataRepl,
                             required_replication_listener_settings(generated::StreamCode::kFortsRefdataRepl),
                             &handler),
            "create versioned REFDATA listener");
    require(!listener.open("mode=snapshot+online"), "open versioned REFDATA listener");
    for (int i = 0; i < 8 && !listener.last_callback_error(); ++i)
        require(!connection.process(0), "process versioned REFDATA");
    require(!listener.last_callback_error(),
            "versioned REFDATA OPEN/decode failed: " + listener.last_callback_error().message);
    require(handler.opened && handler.online && handler.session_row && handler.uncommitted_hidden,
            "versioned REFDATA must OPEN, reach ONLINE and project only after commit");
    require(handler.row_size == (spectra912 ? test::kSpectra912FutureSessionRowSize : 540),
            "versioned REFDATA row length differs from vendor layout");
    require(handler.instrument_xlot == spectra912, "fut_instruments did not bind the versioned xlot_volume field");
    const auto terms = handler.projector.find_future_session_terms(1001);
    const auto dec = private_state::parse_session_decimal;
    require(terms && terms->sess_id == 321 && terms->repl_id == 3101 && terms->source.repl_rev == 3 &&
                terms->settlement_price == dec("102500") && terms->raw_limit_up == dec("10000") &&
                terms->raw_limit_down == dec("10000") && terms->min_step == dec("250") &&
                terms->bounds.interval_valid && terms->bounds.lower == dec("92500") &&
                terms->bounds.upper == dec("112500"),
            "versioned REFDATA changed exact settlement/limits/grid or committed price bounds");
    const auto instruments = handler.projector.instruments();
    const auto instrument =
        std::find_if(instruments.begin(), instruments.end(), [](const auto& value) { return value.isin_id == 1001; });
    require(instrument != instruments.end() && instrument->state == 1,
            "reordered 9.12 state field was not decoded at its negotiated offset");
    require(terms->lot_volume_units == expected_lot && instrument->lot_volume_units == expected_lot,
            "versioned REFDATA did not project exact lot volume or fence only the conflicting instrument");
}

static std::size_t require_captured_schema_subset() {
    const auto streams = test::captured_server_streams();
    require(streams.size() == 8, "native schema fixture must identify all eight captured product streams");
    for (const auto stream :
         {generated::StreamCode::kFortsTradeRepl, generated::StreamCode::kFortsUserorderbookRepl,
          generated::StreamCode::kFortsPosRepl, generated::StreamCode::kFortsPartRepl,
          generated::StreamCode::kFortsRefdataRepl, generated::StreamCode::kFortsAggrRepl,
          generated::StreamCode::kFortsSessionstateRepl, generated::StreamCode::kFortsInstrumentstateRepl})
        require(std::count(streams.begin(), streams.end(), stream) == 1,
                "native schema fixture missing or duplicating a captured product stream");
    const auto tables = test::captured_server_tables();
    const auto require_table = [&](generated::TableCode table) {
        const auto* descriptor = generated::FindTableByCode(table);
        require(std::count(tables.begin(), tables.end(), table) == 1,
                "required table not present in native capture: " + std::string(descriptor->stream_name) + "." +
                    std::string(descriptor->table_name));
    };
    const auto session = test::server_schema_fields(generated::TableCode::kFortsRefdataReplSession);
    require(!session.empty(), "captured CGate 9.9 REFDATA session table missing");
    for (const auto obsolete : {"inter_cl_begin", "inter_cl_end", "inter_cl_state"})
        require(std::none_of(session.begin(), session.end(),
                             [&](const auto& field) { return field.field_name == obsolete; }),
                "captured CGate 9.9 session fixture contains obsolete field: " + std::string(obsolete));
    // PART account balances are not consumed. Its session-event table is the
    // retained contract and must remain available with tables=sys_events.
    require_table(generated::TableCode::kFortsPartReplSysEvents);
    std::size_t checked{};
    for (const auto& table : generated::TableDescriptors()) {
        if (table.stream_id == static_cast<std::uint32_t>(generated::StreamCode::kFortsDealsRepl))
            continue; // Public DEALS qualification is deferred.
        const auto required = generated::FieldsForTable(table.table_code);
        if (required.empty())
            continue; // Ignored server tables do not add required fields.
        require_table(table.table_code);
        const auto captured = test::server_schema_fields(table.table_code);
        require(!captured.empty(), "required table absent from captured CGate 9.9 schema: " +
                                       std::string(table.stream_name) + "." + std::string(table.table_name));
        for (const auto& field : required) {
            const auto label = std::string(table.stream_name) + "." + std::string(table.table_name) + "." +
                               std::string(field.field_name);
            const auto actual = std::find_if(captured.begin(), captured.end(), [&](const auto& candidate) {
                return candidate.field_name == field.field_name;
            });
            require(actual != captured.end(), "required field absent from captured CGate 9.9 schema: " + label);
            require(std::count_if(captured.begin(), captured.end(),
                                  [&](const auto& candidate) { return candidate.field_name == field.field_name; }) ==
                            1 &&
                        actual->field_code == field.field_code && actual->type_token == field.type_token,
                    "required field incompatible with captured CGate 9.9 schema: " + label);
            ++checked;
        }
    }
    return checked;
}

struct FilteredRows final : Plaza2ListenerEventHandler {
    generated::StreamCode stream{};
    std::string expected;
    std::size_t rows{}, clears{};
    bool opened{}, online{};
    std::vector<generated::TableCode> seen;

    Plaza2Error on_plaza2_listener_event(const Plaza2ListenerEvent& event) override {
        require(event.stream_code == stream, "filtered callback changed stream");
        opened |= event.kind == Plaza2ListenerEventKind::Open;
        online |= event.kind == Plaza2ListenerEventKind::Online;
        if (event.kind == Plaza2ListenerEventKind::StreamData || event.kind == Plaza2ListenerEventKind::ClearDeleted) {
            const auto* table = generated::FindTableByCode(event.table_code);
            require(table &&
                        ("," + expected + ",").find("," + std::string(table->table_name) + ",") != std::string::npos,
                    "filtered subscription delivered an unrequested or misindexed table");
            if (event.kind == Plaza2ListenerEventKind::StreamData) {
                ++rows;
                seen.push_back(event.table_code);
                const auto fields = generated::FieldsForTable(event.table_code);
                for (const auto& field : event.fields)
                    require(
                        std::any_of(fields.begin(), fields.end(),
                                    [&](const auto& descriptor) { return descriptor.field_code == field.field_code; }),
                        "filtered schema index decoded another table's fields");
            } else {
                ++clears;
            }
        }
        return {};
    }
};

static void require_filtered_subscriptions(Plaza2Connection& connection, const test::fake::Control& fake) {
    using enum generated::StreamCode;
    // Independent declaration: changes to a production allowlist must not
    // silently expand the streams described in the certification questionnaire.
    const std::array contracts{
        std::pair{kFortsTradeRepl, "orders_log,user_deal,heartbeat,sys_events"},
        std::pair{kFortsUserorderbookRepl, "orders,info"},
        std::pair{kFortsPosRepl, "position,info"},
        std::pair{kFortsPartRepl, "sys_events"},
        std::pair{kFortsRefdataRepl, "session,fut_instruments,fut_sess_contents,fut_vcb,sys_messages"},
        std::pair{kFortsSessionstateRepl, "session_state"},
        std::pair{kFortsInstrumentstateRepl, "instrument_state,sys_events"},
        std::pair{kFortsAggrRepl, "orders_aggr,sys_events"},
        std::pair{kFortsDealsRepl, "deal"}};
    for (const auto& [stream, names] : contracts) {
        require(required_replication_tables(stream) == names, "production table allowlist changed unexpectedly");
        test::fake::Scenario scenario;
        scenario.options[static_cast<std::size_t>(test::fake::Option::SchemeExtraTable)] = "1";
        scenario.options[static_cast<std::size_t>(test::fake::Option::CgateClearDeletedInsideTransaction)] = "1";
        fake.configure(scenario);
        FilteredRows handler;
        handler.stream = stream;
        handler.expected = names;
        Plaza2Listener listener;
        require(!listener.create(connection, stream, required_replication_listener_settings(stream), &handler),
                "create filtered replication listener");
        require(!listener.open("mode=snapshot+online"), "open filtered replication listener");
        for (int i = 0; i < 8 && !listener.last_callback_error(); ++i)
            require(!connection.process(0), "process filtered replication listener");
        require(!listener.last_callback_error(),
                "filtered schema or row decode failed: " + listener.last_callback_error().message);
        require(handler.opened && handler.online && (handler.rows > 0 || stream == kFortsPartRepl) &&
                    handler.clears > 0,
                "filtered listener did not decode rows/clear indices and reach ONLINE: " + std::string(names) +
                    " rows=" + std::to_string(handler.rows) + " clears=" + std::to_string(handler.clears) +
                    " opened=" + std::to_string(handler.opened) + " online=" + std::to_string(handler.online));
        if (stream == kFortsTradeRepl)
            require(std::find(handler.seen.begin(), handler.seen.end(),
                              generated::TableCode::kFortsTradeReplUserDeal) != handler.seen.end(),
                    "filtered TRADE user_deal was lost after its full-server index changed");
        require(!listener.close() && !listener.destroy(), "close filtered replication listener");
        // Missing tables remain fatal with filtering. A filtered or reordered
        // descriptor must never turn incomplete reconstruction into readiness.
        for (const auto& table : generated::TablesForStream(stream)) {
            if (("," + std::string(names) + ",").find("," + std::string(table.table_name) + ",") == std::string::npos)
                continue;
            scenario = {};
            scenario.omitted_schema_table = table.table_code;
            fake.configure(scenario);
            IgnoreRows ignored;
            Plaza2Listener missing;
            require(!missing.create(connection, stream, required_replication_listener_settings(stream), &ignored),
                    "create missing-table filtered listener");
            const auto opened = missing.open("mode=snapshot+online");
            for (int i = 0; i < 8 && !missing.last_callback_error(); ++i)
                (void)connection.process(0);
            const auto error = opened ? opened : missing.last_callback_error();
            require(error && (error.message.find(table.table_name) != std::string::npos ||
                              error.message.find("REQUIRED_TABLES") != std::string::npos),
                    "filtered listener accepted a missing required table: " + std::string(table.table_name));
        }
    }
    fake.configure({});
}

int main(int argc, char** argv) {
    try {
        require(argc == 2, "fake runtime path required");
        require_full_order_log_layout_coverage();
        require_committed_native_refdata();
        const auto captured_fields = require_captured_schema_subset();
        const auto legacy = test::server_schema_fields(generated::TableCode::kFortsRefdataReplFutSessContents);
        const auto updated = test::spectra912_future_session_schema();
        const auto named = [](auto fields, std::string_view name) -> const test::ServerSchemaField& {
            const auto found =
                std::find_if(fields.begin(), fields.end(), [&](const auto& field) { return field.field_name == name; });
            require(found != fields.end(), "vendor fixture field absent: " + std::string(name));
            return *found;
        };
        require(legacy.size() == 51 && updated.size() == 48 &&
                    named(legacy, "settlement_price_open").native_offset == 212 &&
                    std::none_of(updated.begin(), updated.end(),
                                 [](const auto& field) { return field.field_name == "settlement_price_open"; }) &&
                    named(legacy, "settlement_price").native_offset == 303 &&
                    named(updated, "settlement_price").native_offset == 212 &&
                    named(updated, "xlot_volume").type_token == "d16.8" &&
                    named(legacy, "state").native_offset == 324 && named(updated, "state").native_offset == 512,
                "9.9/9.12 fixtures must retain their actual independent vendor layouts");
        const auto root = test::make_temp_directory("schema-contract");
        const auto fixture =
            test::materialize_runtime_fixture(root, argv[1], Plaza2Environment::Test,
                                              test::build_vendor_like_runtime_scheme("SPECTRA 9.9.0", "9.9", "T1"));
        test::fake::Control fake(fixture.library_path);
        Plaza2Settings settings;
        settings.runtime_root = fixture.root;
        settings.env_open_settings = "ini=config/t1.ini;key=00000000";
        Plaza2Env env;
        require(!env.open(settings), "open environment");
        Plaza2Connection connection;
        require(!connection.create(env, "p2tcp://127.0.0.1:4101;app_name=schema_contract"), "create connection");
        require(!connection.open({}), "open connection");
        // The actual 9.12 shape is intentionally tested first: the old metadata
        // rejects it at OPEN on the removed settlement_price_open field.
        require_refdata_projection(connection, fake, true);
        require_refdata_projection(connection, fake, false);
        using enum generated::FieldCode;
        require_refdata_projection(connection, fake, true, {}, {}, 0, "0.12345678", 12'345'678);
        require_refdata_projection(connection, fake, true, kFortsRefdataReplFutSessContentsLotVolume, {}, 1,
                                   "0.00000001", 1);
        require_refdata_projection(connection, fake, true, kFortsRefdataReplFutSessContentsXlotVolume);
        require_refdata_projection(connection, fake, true, {}, {}, 1, "0.12345678", std::nullopt);
        require_refdata_projection(connection, fake, true, {}, {}, 1, "invalid", std::nullopt);
        const auto obsolete = static_cast<generated::FieldCode>(0x8453894Eu);
        require_refdata_projection(connection, fake, false, obsolete);
        require_refdata_projection(connection, fake, false, obsolete, "invalid_type");
        require_filtered_subscriptions(connection, fake);
        IgnoreRows handler;
        std::size_t checked{};
        // These native tables do not participate in own regular-futures
        // state. Their server fields must not become entry requirements.
        for (const auto table :
             {generated::TableCode::kFortsTradeReplMultilegOrdersLog,
              generated::TableCode::kFortsTradeReplUserMultilegDeal,
              generated::TableCode::kFortsUserorderbookReplMultilegOrders,
              generated::TableCode::kFortsUserorderbookReplOrdersCurrentday,
              generated::TableCode::kFortsUserorderbookReplMultilegOrdersCurrentday,
              generated::TableCode::kFortsUserorderbookReplInfoCurrentday,
              generated::TableCode::kFortsPosReplPositionSa, generated::TableCode::kFortsPartReplPart,
              generated::TableCode::kFortsPartReplPartSa, generated::TableCode::kFortsRefdataReplOptSessContents,
              generated::TableCode::kFortsRefdataReplMultilegDict,
              generated::TableCode::kFortsRefdataReplInstr2matchingMap}) {
            const auto* descriptor = generated::FindTableByCode(table);
            const auto stream = static_cast<generated::StreamCode>(descriptor->stream_id);
            const auto server = test::server_schema_fields(table);
            require(server.size() > 3, "unused native schema fixture missing");
            for (const bool missing : {true, false}) {
                test::fake::Scenario scenario;
                scenario.mutated_schema_field = server[3].field_code;
                scenario.omit_schema_field = missing;
                scenario.schema_field_type = missing ? "" : "invalid_type";
                fake.configure(scenario);
                Plaza2Listener listener;
                require(
                    !listener.create(connection, stream, "p2repl://" + std::string(descriptor->stream_name), &handler),
                    "create listener with unrelated native table");
                const auto opened = listener.open("mode=snapshot+online");
                for (int i = 0; i < 8 && !listener.last_callback_error(); ++i)
                    (void)connection.process(0);
                require(!opened && !listener.last_callback_error(),
                        "unused native field incorrectly became a schema requirement: " +
                            std::string(descriptor->table_name));
                ++checked;
            }
        }
        // The retained descriptors are the decoder's consumed field contract, not the full server scheme.
        // Exercise every one: this also catches new consumed fields omitted from validation later.
        for (const auto& table : generated::TableDescriptors()) {
            const auto stream = static_cast<generated::StreamCode>(table.stream_id);
            if (stream == generated::StreamCode::kFortsDealsRepl)
                continue; // Public DEALS qualification is deferred.
            for (const auto& field : generated::FieldsForTable(table.table_code)) {
                for (const bool spectra912 : {false, true}) {
                    if (spectra912 && table.table_code != generated::TableCode::kFortsRefdataReplFutSessContents &&
                        table.table_code != generated::TableCode::kFortsRefdataReplFutInstruments)
                        continue;
                    for (const bool missing : {true, false}) {
                        test::fake::Scenario scenario;
                        scenario.spectra912_refdata_schema = spectra912;
                        scenario.mutated_schema_field = field.field_code;
                        scenario.omit_schema_field = missing;
                        scenario.schema_field_type = missing ? "" : "invalid_type";
                        fake.configure(scenario);
                        Plaza2Listener listener;
                        require(!listener.create(connection, stream, "p2repl://" + std::string(table.stream_name),
                                                 &handler),
                                "create listener");
                        const auto opened = listener.open("mode=snapshot+online");
                        for (int i = 0; i < 8 && !listener.last_callback_error(); ++i)
                            (void)connection.process(0);
                        const auto& error = listener.last_callback_error();
                        const auto label = std::string(table.table_name) + "." + std::string(field.field_name);
                        if (spectra912 && missing &&
                            (field.field_code == kFortsRefdataReplFutSessContentsLotVolume ||
                             field.field_code == kFortsRefdataReplFutInstrumentsLotVolume)) {
                            require(!opened && !error, "9.12 xlot_volume must be sufficient at OPEN");
                            continue;
                        }
                        require((opened.code == Plaza2ErrorCode::IncompatibleScheme ||
                                 error.code == Plaza2ErrorCode::IncompatibleScheme) &&
                                    (opened.message + error.message).find(label) != std::string::npos,
                                (missing ? "missing consumed field accepted: " : "retyped consumed field accepted: ") +
                                    label);
                        ++checked;
                    }
                }
            }
        }
        test::fake::Scenario bad_extended_lot;
        bad_extended_lot.spectra912_refdata_schema = true;
        bad_extended_lot.mutated_schema_field = kFortsRefdataReplFutSessContentsXlotVolume;
        bad_extended_lot.schema_field_type = "i4";
        fake.configure(bad_extended_lot);
        Plaza2Listener listener;
        require(!listener.create(connection, generated::StreamCode::kFortsRefdataRepl,
                                 required_replication_listener_settings(generated::StreamCode::kFortsRefdataRepl),
                                 &handler),
                "create REFDATA listener for invalid xlot_volume");
        const auto opened = listener.open("mode=snapshot+online");
        for (int i = 0; i < 8 && !listener.last_callback_error(); ++i)
            (void)connection.process(0);
        require((opened.message + listener.last_callback_error().message).find("fut_sess_contents.xlot_volume") !=
                    std::string::npos,
                "retyped xlot_volume accepted at OPEN");
        fake.configure({});
        std::cout << "validated " << captured_fields << " captured fields and " << checked
                  << " missing/retyped field cases\n";
        test::remove_tree(root);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
