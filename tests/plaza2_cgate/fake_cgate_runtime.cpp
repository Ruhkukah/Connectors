#include <unistd.h>
#include "fake_cgate_abi.hpp"
#include "fake_cgate_control.hpp"
#include "fixtures/server_schema.hpp"
#include "fixtures/server_schema_912.hpp"
#include <deque>
#include "moex/plaza2/cgate/plaza2_public_decode.hpp"
#include "../plaza2_trade/fixtures/cgate99_messages.hpp"
#include "moex/plaza2/cgate/plaza2_metadata.hpp"

#include <fstream>
#include <initializer_list>
#include "moex/plaza2/cgate/plaza2_fixed_point.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <map>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using moex::plaza2::generated::FieldCode;
using moex::plaza2::generated::FindFieldByCode;
using moex::plaza2::generated::FindStreamByCode;
using moex::plaza2::generated::FindTableByCode;
using moex::plaza2::generated::StreamCode;
using moex::plaza2::generated::StreamDescriptors;
using moex::plaza2::generated::TableCode;
using moex::plaza2::generated::ValueClass;

constexpr std::uint32_t kCgErrOk = 0;
constexpr std::uint32_t kCgRangeBegin = 131072;
constexpr std::uint32_t kCgErrInternal = kCgRangeBegin;
constexpr std::uint32_t kCgErrInvalidArgument = kCgRangeBegin + 1;
constexpr std::uint32_t kCgErrTimeout = kCgRangeBegin + 3;
constexpr std::uint32_t kCgErrIncorrectState = kCgRangeBegin + 5;
constexpr std::uint32_t kCgErrBufferTooSmall = kCgRangeBegin + 7;
constexpr std::uint32_t kCgErrServiceUnavailable = 36866;

constexpr std::uint32_t kStateClosed = 0;
constexpr std::uint32_t kStateError = 1;
constexpr std::uint32_t kStateOpening = 2;
constexpr std::uint32_t kStateActive = 3;

constexpr std::uint32_t kCgMsgOpen = 0x100;
constexpr std::uint32_t kCgMsgClose = 0x101;
constexpr std::uint32_t kCgMsgData = 0x110;
constexpr std::uint32_t kCgMsgStreamData = 0x120;
constexpr std::uint32_t kCgMsgTnBegin = 0x200;
constexpr std::uint32_t kCgMsgTnCommit = 0x210;
constexpr std::uint32_t kCgMsgP2MqTimeout = 0x1001;
constexpr std::uint32_t kCgMsgP2replLifenum = 0x1110;
constexpr std::uint32_t kCgMsgP2replClearDeleted = 0x1111;
constexpr std::uint32_t kCgMsgP2replOnline = 0x1112;
constexpr std::uint32_t kCgMsgP2replReplState = 0x1115;

namespace fixture = moex::plaza2::test::fake;
using fixture::Option;
using FakeValueKind = fixture::FieldKind;
using FakeFieldValue = fixture::Field;
fixture::Scenario scenario;
// Explicit INI opt-in for a separately exec'd fake FOL runner; never enabled by environment.
std::string fol_runner_profile;
std::filesystem::path fol_runner_posts, fol_runner_control, fol_runner_dtc_ledger;
std::chrono::steady_clock::time_point fol_runner_next_activity{};
bool fol_runner_wrong_session{};
struct FolRunnerOrder {
    std::int64_t id{20003}, ext_id{100};
    std::string price{"102500"};
    std::int32_t dir{1}, amount{1};
    bool present{}, cancelled{}, filled{};
    std::uint64_t revision{};
};
std::array<FolRunnerOrder, 10> fol_runner_orders;
auto& fol_runner_order = fol_runner_orders[0];
std::int64_t fol_runner_reply_id{20003};
std::int64_t fol_matrix_next_id{};
std::int32_t fol_matrix_cancelled_count{};
enum class MatrixBulk { Idle, ReplyPending, Yield };
MatrixBulk fol_matrix_bulk{};
bool fol_matrix_profile() {
    return fol_runner_profile == "matrix" || fol_runner_profile == "matrix-five" ||
           fol_runner_profile == "matrix-dtc" || fol_runner_profile == "matrix-dtc-recovery";
}
std::deque<fixture::Event> queued_events;
std::vector<fixture::PostedCommand> posted_commands;
std::unordered_map<StreamCode, std::uint64_t> listener_opens;
std::string last_trade_open_settings, last_connection_settings;
std::unordered_map<StreamCode, std::string> last_listener_open_settings, last_listener_settings;
constexpr StreamCode kFullOrderLogStreamCode = static_cast<StreamCode>(0xF0110001u);
std::uint64_t process_calls{}, full_refdata_count{1};
std::uint32_t last_process_timeout{};
std::int64_t last_post_started_steady_ns{};
const char* option(Option option) {
    const auto& value = scenario.options[static_cast<std::size_t>(option)];
    return value.empty() ? nullptr : value.c_str();
}
void clear_option(Option option) {
    scenario.options[static_cast<std::size_t>(option)].clear();
}

struct FakeMessageScript {
    TableCode table_code{};
    std::int64_t rev{0};
    std::vector<FakeFieldValue> fields;
};

struct OwnedField {
    CgFieldDesc desc{};
    std::string name;
    std::string type_token;
};

struct OwnedMessage {
    CgMessageDesc desc{};
    std::string name;
    std::vector<std::unique_ptr<OwnedField>> fields;
};

struct OwnedScheme {
    CgSchemeDesc desc{};
    std::vector<std::unique_ptr<OwnedMessage>> messages;
};

struct FieldPlan {
    FieldCode field_code{};
    ValueClass value_class{ValueClass::kSignedInteger};
    std::size_t offset{0};
    std::size_t size{0};
    std::string type_token;
};

struct MessagePlan {
    std::size_t msg_index{0};
    TableCode table_code{};
    std::string message_name;
    std::vector<FieldPlan> fields;
    std::size_t row_size{0};
    std::optional<std::int64_t> revision_floor{};
};

struct FakeConnection;

struct FakeReply {
    std::uint32_t message_id{0};
    std::string message_name;
    std::uint32_t user_id{0};
    std::vector<std::byte> payload;
    bool timed_out{false};
};

struct FakeListener {
    std::uint32_t state{kStateClosed};
    std::string settings;
    FakeConnection* connection{nullptr};
    CgListenerCallback callback{nullptr};
    void* callback_data{nullptr};
    StreamCode stream_code{};
    bool reply_listener{false};
    bool tables_filtered{false};
    std::unique_ptr<OwnedScheme> scheme;
    std::vector<MessagePlan> message_plans;
    bool script_emitted{false};
    std::uint32_t open_attempt_count{0};
    std::string open_settings;
};

struct FakeConnection {
    std::uint32_t state{kStateClosed};
    std::string settings;
    std::vector<FakeListener*> listeners;
    std::vector<FakeReply> pending_replies;
    bool script_emitted{false};
    bool liveness_event_emitted{false};
    bool userbook_periodic_clear_emitted{false};
    bool userbook_periodic_info_emitted{false};
    bool pos_anchor_drift_emitted{false};
    bool forced_trade_terminal_emitted{false};
    bool session_price_revision_emitted{false};
    bool next_session_prepublished{false};
    bool live_session_switched{false};
    bool first_order_bbo_shift_emitted{false};
    bool unrelated_aggr_update_emitted{false};
    bool trade_open_error_seen{false};
    std::uint32_t trade_lifenum{7};
};

struct FakePublisher {
    std::uint32_t state{kStateClosed};
    FakeConnection* connection{nullptr};
    std::string settings;
    std::unique_ptr<OwnedScheme> scheme;
};

struct FakePublisherMessage {
    CgMsgData message{};
    std::string name;
    std::vector<std::byte> payload;
};

bool g_env_open = false;
bool g_cancel_after_cleanup = false;
std::uint32_t g_persistent_order_epoch = 0;
std::uint64_t g_pub_msgnew_calls = 0;
std::uint64_t g_pub_post_calls = 0;
std::uint64_t g_pub_msgfree_calls = 0;
std::uint64_t g_env_open_count = 0;
std::uint64_t g_status_open_count = 0;
std::uint64_t g_conn_new_count = 0;
std::array<std::uint64_t, 4> successful_closes{}; // environment, connection, listener, publisher
std::unordered_map<void*, FakePublisherMessage*> g_publisher_messages;
std::unordered_map<StreamCode, std::uint64_t> listener_handles;

std::uint32_t configured_result(Option variable) {
    const auto* value = option(variable);
    if (value == nullptr || *value == '\0' || std::string_view(value) == "ok") {
        return kCgErrOk;
    }
    if (std::string_view(value) == "timeout") {
        return kCgErrTimeout;
    }
    if (std::string_view(value) == "invalid") {
        return kCgErrInvalidArgument;
    }
    const auto text = std::string_view(value);
    std::uint32_t result = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
    if (parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size()) {
        return result;
    }
    return kCgRangeBegin;
}

bool configured_reply_timeout() {
    const auto* value = option(Option::PubReplyMode);
    return value != nullptr && std::string_view(value) == "timeout";
}

std::string copy_c_string(const char* value, std::size_t size) {
    if (value == nullptr || size == 0) {
        return {};
    }
    const auto* end = static_cast<const char*>(std::memchr(value, '\0', size));
    const auto count = end == nullptr ? size : static_cast<std::size_t>(end - value);
    return std::string(value, count);
}

template <unsigned FractionalDigits>
std::optional<std::array<std::uint8_t, 10 + FractionalDigits % 2>> encode_decimal(std::string_view text) {
    const auto scaled = moex::plaza2::cgate::parse_fixed_point(text, FractionalDigits, true, 16);
    if (!scaled.has_value())
        return std::nullopt;

    const auto magnitude =
        *scaled < 0 ? static_cast<std::uint64_t>(-(*scaled + 1)) + 1U : static_cast<std::uint64_t>(*scaled);
    std::array<std::uint8_t, 10 + FractionalDigits % 2> encoded{FractionalDigits, 16};
    auto base100 = magnitude * (FractionalDigits % 2 == 0 ? 1U : 10U);
    for (std::size_t index = encoded.size(); index-- > 2;)
        encoded[index] = static_cast<std::uint8_t>(base100 % 100U), base100 /= 100U;
    if (*scaled < 0)
        encoded[2] |= 0x80U;
    return encoded;
}

auto encode_d16_5(std::string_view text) {
    return encode_decimal<5>(text);
}

std::optional<std::string> format_d16_5(const moex::plaza2::public_wire::Bcd16_5& bytes) {
    const auto decoded = moex::plaza2::public_wire::decimal_value(bytes);
    if (!decoded.has_value())
        return std::nullopt;

    const auto magnitude = decoded->mantissa < 0 ? static_cast<std::uint64_t>(-(decoded->mantissa + 1)) + 1U
                                                 : static_cast<std::uint64_t>(decoded->mantissa);
    const auto whole = magnitude / moex::plaza2::cgate::kPlaza2D16_5PriceScale;
    const auto fractional = magnitude % static_cast<std::uint64_t>(moex::plaza2::cgate::kPlaza2D16_5PriceScale);
    std::string result;
    if (decoded->mantissa < 0)
        result.push_back('-');
    result += std::to_string(whole);
    if (fractional != 0) {
        auto fraction =
            std::to_string(fractional + static_cast<std::uint64_t>(moex::plaza2::cgate::kPlaza2D16_5PriceScale))
                .substr(1);
        while (!fraction.empty() && fraction.back() == '0')
            fraction.pop_back();
        result.push_back('.');
        result += fraction;
    }
    return result;
}

std::size_t size_for_value_class(ValueClass value_class, std::string_view type_token) {
    switch (value_class) {
    case ValueClass::kSignedInteger:
    case ValueClass::kUnsignedInteger:
        return 8;
    case ValueClass::kFixedString:
    case ValueClass::kFloatingPoint:
        return 32;
    case ValueClass::kDecimal:
        return type_token == "d16.5" ? sizeof(moex::plaza2::public_wire::Bcd16_5) : 32;
    case ValueClass::kTimestamp:
        return sizeof(CgTime);
    case ValueClass::kBinary:
        return 16;
    }
    return 8;
}

std::size_t publisher_payload_size(std::string_view message_name) {
    // Sizes match the reviewed CGate command layouts used by the codec fixtures.
    if (message_name == "AddOrder") {
        return sizeof(official_cgate99::AddOrder);
    }
    if (message_name == "DelOrder") {
        return sizeof(official_cgate99::DelOrder);
    }
    if (message_name == "DelUserOrders") {
        return sizeof(official_cgate99::DelUserOrders);
    }
    if (message_name == "MoveOrder")
        return sizeof(official_cgate99::MoveOrder);
    return 8;
}

template <typename T> void write_reply_scalar(std::vector<std::byte>& payload, std::size_t offset, T value) {
    if (offset + sizeof(T) <= payload.size()) {
        std::memcpy(payload.data() + offset, &value, sizeof(T));
    }
}

bool fake_flag(Option name);

std::vector<std::byte> make_trade_reply(std::string_view message_name) {
    const bool add = message_name == "AddOrder";
    const bool recovery = message_name == "DelUserOrders";
    const bool move = message_name == "MoveOrder";
    std::vector<std::byte> payload(move ? sizeof(official_cgate99::FORTS_MSG176)
                                        : 4 + sizeof(official_cgate99::FORTS_MSG179::message) + (add ? 8 : 4));
    const auto* code_text = option(Option::PubReplyCode);
    const auto command_rejected = (message_name == "DelOrder" && fake_flag(Option::PubReplyRejectDel)) ||
                                  (message_name == "DelUserOrders" && fake_flag(Option::PubReplyRejectRecovery));
    const auto code = command_rejected || (code_text != nullptr && std::string_view(code_text) == "reject") ? 1
                      : code_text ? static_cast<std::int32_t>(std::strtol(code_text, nullptr, 10))
                                  : 0;
    write_reply_scalar(payload, 0, static_cast<std::int32_t>(code));
    const std::string message = code == 0 ? "OK" : "REJECTED";
    std::memcpy(payload.data() + 4, message.data(), std::min<std::size_t>(message.size(), 254));
    if (add) {
        const auto* id_text = option(Option::PubReplyOrderId);
        const auto order_id = id_text == nullptr
                                  ? (fol_runner_profile.empty() ? std::int64_t{20003} : fol_runner_reply_id)
                                  : std::strtoll(id_text, nullptr, 10);
        write_reply_scalar(payload, 4 + sizeof(official_cgate99::FORTS_MSG179::message), order_id);
    } else if (move) {
        const auto id = fol_matrix_profile() ? fol_runner_reply_id : std::int64_t{20004};
        write_reply_scalar(payload, offsetof(official_cgate99::FORTS_MSG176, order_id1), id);
        write_reply_scalar(payload, offsetof(official_cgate99::FORTS_MSG176, order_id2), std::int64_t{20005});
    } else {
        const auto count = fol_matrix_profile() ? fol_matrix_cancelled_count : recovery ? 1 : 0;
        write_reply_scalar(payload, 4 + sizeof(official_cgate99::FORTS_MSG179::message), count);
    }
    return payload;
}

template <typename T> void write_scalar(std::byte* dest, T value, std::size_t size) {
    std::memset(dest, 0, size);
    std::memcpy(dest, &value, std::min(size, sizeof(T)));
}

CgTime make_cg_time(std::uint64_t unix_seconds) {
    const auto raw = static_cast<std::time_t>(unix_seconds);
    const auto* utc = std::gmtime(&raw);
    CgTime value{};
    if (utc == nullptr) {
        return value;
    }
    value.year = static_cast<std::uint16_t>(utc->tm_year + 1900);
    value.month = static_cast<std::uint8_t>(utc->tm_mon + 1);
    value.day = static_cast<std::uint8_t>(utc->tm_mday);
    value.hour = static_cast<std::uint8_t>(utc->tm_hour);
    value.minute = static_cast<std::uint8_t>(utc->tm_min);
    value.second = static_cast<std::uint8_t>(utc->tm_sec);
    value.msec = fake_flag(Option::TimestampMilliseconds) ? 321 : 0;
    return value;
}

std::vector<FakeMessageScript> base_script_for_stream(StreamCode stream_code) {
    using enum FakeValueKind;
    using enum StreamCode;
    using enum TableCode;

    switch (stream_code) {
    case kFortsDealsRepl:
        return {
            {.table_code = kFortsDealsReplDeal,
             .rev = 91,
             .fields = {
                 {.field_code = FieldCode::kFortsDealsReplDealReplId, .kind = SignedInteger, .signed_value = 91},
                 {.field_code = FieldCode::kFortsDealsReplDealReplRev, .kind = SignedInteger, .signed_value = 91},
                 {.field_code = FieldCode::kFortsDealsReplDealReplAct, .kind = SignedInteger, .signed_value = 0},
                 {.field_code = FieldCode::kFortsDealsReplDealSessId, .kind = SignedInteger, .signed_value = 321},
                 {.field_code = FieldCode::kFortsDealsReplDealIsinId, .kind = SignedInteger, .signed_value = 1001},
                 {.field_code = FieldCode::kFortsDealsReplDealIdDeal, .kind = SignedInteger, .signed_value = 9001},
                 {.field_code = FieldCode::kFortsDealsReplDealXpos, .kind = SignedInteger, .signed_value = 123},
                 {.field_code = FieldCode::kFortsDealsReplDealXamount, .kind = SignedInteger, .signed_value = 3},
                 {.field_code = FieldCode::kFortsDealsReplDealPublicOrderIdBuy,
                  .kind = SignedInteger,
                  .signed_value = 42},
                 {.field_code = FieldCode::kFortsDealsReplDealPublicOrderIdSell,
                  .kind = SignedInteger,
                  .signed_value = 43},
                 {.field_code = FieldCode::kFortsDealsReplDealPrice, .kind = Text, .text = "102500.12500"},
                 {.field_code = FieldCode::kFortsDealsReplDealMoment, .kind = Timestamp, .unsigned_value = 1700000000},
                 {.field_code = FieldCode::kFortsDealsReplDealMomentNs,
                  .kind = UnsignedInteger,
                  .unsigned_value = 1700000000123456789ULL},
                 {.field_code = FieldCode::kFortsDealsReplDealNosystem, .kind = SignedInteger, .signed_value = 0},
                 {.field_code = FieldCode::kFortsDealsReplDealXstatusBuy, .kind = SignedInteger, .signed_value = 0},
                 {.field_code = FieldCode::kFortsDealsReplDealXstatusSell, .kind = SignedInteger, .signed_value = 0},
                 {.field_code = FieldCode::kFortsDealsReplDealXstatus2Buy, .kind = SignedInteger, .signed_value = 0},
                 {.field_code = FieldCode::kFortsDealsReplDealXstatus2Sell, .kind = SignedInteger, .signed_value = 0},
             }}};
    case kFortsAggrRepl:
        return {
            {
                .table_code = kFortsAggrReplOrdersAggr,
                .rev = 21,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrReplId,
                         .kind = SignedInteger,
                         .signed_value = 2101},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrReplRev,
                         .kind = SignedInteger,
                         .signed_value = 21},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrReplAct,
                         .kind = SignedInteger,
                         .signed_value = 0},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrIsinId,
                         .kind = SignedInteger,
                         .signed_value = 1001},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrPrice, .kind = Text, .text = "102500"},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrVolume,
                         .kind = SignedInteger,
                         .signed_value = 7},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrMoment,
                         .kind = SignedInteger,
                         .signed_value = 1700000010},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrMomentNs,
                         .kind = UnsignedInteger,
                         .unsigned_value = 101},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrDir,
                         .kind = SignedInteger,
                         .signed_value = 1},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrSynthVolume, .kind = Text, .text = "0"},
                    },
            },
            {
                .table_code = kFortsAggrReplOrdersAggr,
                .rev = 22,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrReplId,
                         .kind = SignedInteger,
                         .signed_value = 2102},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrReplRev,
                         .kind = SignedInteger,
                         .signed_value = 22},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrReplAct,
                         .kind = SignedInteger,
                         .signed_value = 0},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrIsinId,
                         .kind = SignedInteger,
                         .signed_value = 1001},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrPrice, .kind = Text, .text = "102750"},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrVolume,
                         .kind = SignedInteger,
                         .signed_value = 5},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrMoment,
                         .kind = SignedInteger,
                         .signed_value = 1700000011},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrMomentNs,
                         .kind = UnsignedInteger,
                         .unsigned_value = 102},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrDir,
                         .kind = SignedInteger,
                         .signed_value = 2},
                        {.field_code = FieldCode::kFortsAggrReplOrdersAggrSynthVolume, .kind = Text, .text = "0"},
                    },
            },
            {
                // This bootstrap sys_events row deliberately looks like the
                // session_data_ready event but is not authoritative: it is
                // delivered before the stream's Online marker.
                .table_code = kFortsAggrReplSysEvents,
                .rev = 23,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsAggrReplSysEventsReplId,
                         .kind = SignedInteger,
                         .signed_value = 2301},
                        {.field_code = FieldCode::kFortsAggrReplSysEventsReplRev,
                         .kind = SignedInteger,
                         .signed_value = 23},
                        {.field_code = FieldCode::kFortsAggrReplSysEventsReplAct,
                         .kind = SignedInteger,
                         .signed_value = 0},
                        {.field_code = FieldCode::kFortsAggrReplSysEventsEventType,
                         .kind = SignedInteger,
                         .signed_value = 1},
                        {.field_code = FieldCode::kFortsAggrReplSysEventsEventId,
                         .kind = SignedInteger,
                         .signed_value = 23},
                        {.field_code = FieldCode::kFortsAggrReplSysEventsSessId,
                         .kind = SignedInteger,
                         .signed_value = 321},
                        {.field_code = FieldCode::kFortsAggrReplSysEventsMessage,
                         .kind = Text,
                         .text = "session_data_ready"},
                        {.field_code = FieldCode::kFortsAggrReplSysEventsServerTime,
                         .kind = UnsignedInteger,
                         .unsigned_value = 1700000012},
                    },
            },
        };
    case kFortsRefdataRepl:
        return {
            {
                .table_code = kFortsRefdataReplSession,
                .rev = 1,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsRefdataReplSessionSessId,
                         .kind = SignedInteger,
                         .signed_value = 321},
                        {.field_code = FieldCode::kFortsRefdataReplSessionBegin,
                         .kind = Timestamp,
                         .unsigned_value = 1700000000},
                        {.field_code = FieldCode::kFortsRefdataReplSessionEnd,
                         .kind = Timestamp,
                         .unsigned_value = 1700003600},
                        {.field_code = FieldCode::kFortsRefdataReplSessionState,
                         .kind = SignedInteger,
                         .signed_value = 1},
                    },
            },
            {
                .table_code = kFortsRefdataReplFutInstruments,
                .rev = 2,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsRefdataReplFutInstrumentsIsinId,
                         .kind = SignedInteger,
                         .signed_value = 1001},
                        {.field_code = FieldCode::kFortsRefdataReplFutInstrumentsIsin,
                         .kind = Text,
                         .text = "RTS-6.26"},
                        {.field_code = FieldCode::kFortsRefdataReplFutInstrumentsShortIsin,
                         .kind = Text,
                         .text = "RIH6"},
                        {.field_code = FieldCode::kFortsRefdataReplFutInstrumentsName,
                         .kind = Text,
                         .text = "RTS Jun 2026"},
                        {.field_code = FieldCode::kFortsRefdataReplFutInstrumentsBaseContractCode,
                         .kind = Text,
                         .text = "RTS"},
                        {.field_code = FieldCode::kFortsRefdataReplFutInstrumentsInstTerm,
                         .kind = SignedInteger,
                         .signed_value = 3},
                        {.field_code = FieldCode::kFortsRefdataReplFutInstrumentsRoundto,
                         .kind = SignedInteger,
                         .signed_value = 2},
                        {.field_code = FieldCode::kFortsRefdataReplFutInstrumentsLotVolume,
                         .kind = SignedInteger,
                         .signed_value = scenario.refdata_legacy_lot_volume},
                        {.field_code = FieldCode::kFortsRefdataReplFutInstrumentsXlotVolume,
                         .kind = Text,
                         .text = scenario.refdata_xlot_volume},
                        {.field_code = FieldCode::kFortsRefdataReplFutInstrumentsTradeModeId,
                         .kind = SignedInteger,
                         .signed_value = 4},
                        {.field_code = FieldCode::kFortsRefdataReplFutInstrumentsMinStep, .kind = Text, .text = "250"},
                        {.field_code = FieldCode::kFortsRefdataReplFutInstrumentsStepPrice,
                         .kind = Text,
                         .text = "12.5"},
                        {.field_code = FieldCode::kFortsRefdataReplFutInstrumentsSettlementPrice,
                         .kind = Text,
                         .text = "105000.5"},
                    },
            },
            {
                .table_code = kFortsRefdataReplFutSessContents,
                .rev = 3,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsReplId,
                         .kind = SignedInteger,
                         .signed_value = 3101},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsReplRev,
                         .kind = SignedInteger,
                         .signed_value = 3},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsReplAct,
                         .kind = SignedInteger,
                         .signed_value = 0},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsSessId,
                         .kind = SignedInteger,
                         .signed_value = 321},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsIsinId,
                         .kind = SignedInteger,
                         .signed_value = 1001},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsShortIsin,
                         .kind = Text,
                         .text = "RIH6"},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsIsin,
                         .kind = Text,
                         .text = "RTS-6.26"},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsName,
                         .kind = Text,
                         .text = "RTS Jun 2026"},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsBaseContractCode,
                         .kind = Text,
                         .text = "RTS"},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsRoundto,
                         .kind = SignedInteger,
                         .signed_value = 2},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsMinStep, .kind = Text, .text = "250"},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsSettlementPrice,
                         .kind = Text,
                         .text = "102500"},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsLimitUp,
                         .kind = Text,
                         .text = "10000"},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsLimitDown,
                         .kind = Text,
                         .text = "10000"},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsLotVolume,
                         .kind = SignedInteger,
                         .signed_value = scenario.refdata_legacy_lot_volume},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsXlotVolume,
                         .kind = Text,
                         .text = scenario.refdata_xlot_volume},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsTradeModeId,
                         .kind = SignedInteger,
                         .signed_value = 4},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsState,
                         .kind = SignedInteger,
                         .signed_value = 1},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsGroupMask,
                         .kind = SignedInteger,
                         .signed_value = 1},
                        {.field_code = FieldCode::kFortsRefdataReplFutSessContentsTradePeriodAccess,
                         .kind = SignedInteger,
                         .signed_value = 1},
                    },
            },
            {
                .table_code = kFortsRefdataReplInstr2matchingMap,
                .rev = 3,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsRefdataReplInstr2matchingMapBaseContractId,
                         .kind = SignedInteger,
                         .signed_value = 500},
                        {.field_code = FieldCode::kFortsRefdataReplInstr2matchingMapMatchingId,
                         .kind = SignedInteger,
                         .signed_value = 3},
                    },
            },
        };
    case kFortsSessionstateRepl:
        return {
            {
                .table_code = kFortsSessionstateReplSessionState,
                .rev = 1,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsSessionstateReplSessionStateReplId,
                         .kind = UnsignedInteger,
                         .unsigned_value = 4101},
                        {.field_code = FieldCode::kFortsSessionstateReplSessionStateReplRev,
                         .kind = SignedInteger,
                         .signed_value = 1},
                        {.field_code = FieldCode::kFortsSessionstateReplSessionStateReplAct,
                         .kind = SignedInteger,
                         .signed_value = 0},
                        {.field_code = FieldCode::kFortsSessionstateReplSessionStateSessId,
                         .kind = SignedInteger,
                         .signed_value = 321},
                        {.field_code = FieldCode::kFortsSessionstateReplSessionStatePublicState,
                         .kind = SignedInteger,
                         .signed_value = 1},
                    },
            },
        };
    case kFortsInstrumentstateRepl:
        return {
            {
                .table_code = kFortsInstrumentstateReplInstrumentState,
                .rev = 1,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsInstrumentstateReplInstrumentStateReplId,
                         .kind = UnsignedInteger,
                         .unsigned_value = 4201},
                        {.field_code = FieldCode::kFortsInstrumentstateReplInstrumentStateReplRev,
                         .kind = SignedInteger,
                         .signed_value = 1},
                        {.field_code = FieldCode::kFortsInstrumentstateReplInstrumentStateReplAct,
                         .kind = SignedInteger,
                         .signed_value = 0},
                        {.field_code = FieldCode::kFortsInstrumentstateReplInstrumentStateIsinId,
                         .kind = SignedInteger,
                         .signed_value = 1001},
                        {.field_code = FieldCode::kFortsInstrumentstateReplInstrumentStatePublicState,
                         .kind = SignedInteger,
                         .signed_value = 1},
                    },
            },
            {
                .table_code = kFortsInstrumentstateReplSysEvents,
                .rev = 2,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsInstrumentstateReplSysEventsReplId,
                         .kind = SignedInteger,
                         .signed_value = 4202},
                        {.field_code = FieldCode::kFortsInstrumentstateReplSysEventsReplRev,
                         .kind = SignedInteger,
                         .signed_value = 2},
                        {.field_code = FieldCode::kFortsInstrumentstateReplSysEventsReplAct,
                         .kind = SignedInteger,
                         .signed_value = 0},
                        {.field_code = FieldCode::kFortsInstrumentstateReplSysEventsEventId,
                         .kind = SignedInteger,
                         .signed_value = 1},
                        {.field_code = FieldCode::kFortsInstrumentstateReplSysEventsSessId,
                         .kind = SignedInteger,
                         .signed_value = 321},
                        {.field_code = FieldCode::kFortsInstrumentstateReplSysEventsEventType,
                         .kind = SignedInteger,
                         .signed_value = 1},
                        {.field_code = FieldCode::kFortsInstrumentstateReplSysEventsMessage,
                         .kind = Text,
                         .text = "session"},
                        {.field_code = FieldCode::kFortsInstrumentstateReplSysEventsServerTime,
                         .kind = SignedInteger,
                         .signed_value = 1700000000},
                    },
            },
        };
    case kFortsPartRepl:
        return {
            {
                .table_code = kFortsPartReplPart,
                .rev = 4,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsPartReplPartClientCode, .kind = Text, .text = "CL001"},
                        {.field_code = FieldCode::kFortsPartReplPartLimitsSet,
                         .kind = SignedInteger,
                         .signed_value = 1},
                        {.field_code = FieldCode::kFortsPartReplPartMoneyFree, .kind = Text, .text = "125000.50"},
                        {.field_code = FieldCode::kFortsPartReplPartMoneyBlocked, .kind = Text, .text = "1200.25"},
                    },
            },
        };
    case kFortsPosRepl:
        return {
            {
                .table_code = kFortsPosReplPosition,
                .rev = 5,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsPosReplPositionClientCode, .kind = Text, .text = "CL001"},
                        {.field_code = FieldCode::kFortsPosReplPositionIsinId,
                         .kind = SignedInteger,
                         .signed_value = 1001},
                        {.field_code = FieldCode::kFortsPosReplPositionAccountType,
                         .kind = SignedInteger,
                         .signed_value = 2},
                        {.field_code = FieldCode::kFortsPosReplPositionXpos, .kind = SignedInteger, .signed_value = 4},
                        {.field_code = FieldCode::kFortsPosReplPositionWaprice, .kind = Text, .text = "104950.25"},
                    },
            },
            {
                .table_code = kFortsPosReplInfo,
                .rev = 6,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsPosReplInfoTradesRev,
                         .kind = SignedInteger,
                         .signed_value = 44},
                        {.field_code = FieldCode::kFortsPosReplInfoTradesLifenum,
                         .kind = SignedInteger,
                         .signed_value = 7},
                        {.field_code = FieldCode::kFortsPosReplInfoServerTime,
                         .kind = Timestamp,
                         .unsigned_value = 1700000001},
                    },
            },
        };
    case kFortsUserorderbookRepl:
        return {
            {
                .table_code = kFortsUserorderbookReplInfo,
                .rev = 6,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsUserorderbookReplInfoPublicationState,
                         .kind = SignedInteger,
                         .signed_value = 1},
                        {.field_code = FieldCode::kFortsUserorderbookReplInfoTradesRev,
                         .kind = SignedInteger,
                         .signed_value = 1001},
                        {.field_code = FieldCode::kFortsUserorderbookReplInfoTradesLifenum,
                         .kind = SignedInteger,
                         .signed_value = 7},
                        {.field_code = FieldCode::kFortsUserorderbookReplInfoMoment,
                         .kind = Timestamp,
                         .unsigned_value = 1700000002},
                    },
            },
            {
                .table_code = kFortsUserorderbookReplOrdersCurrentday,
                .rev = 7,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayPublicOrderId,
                         .kind = SignedInteger,
                         .signed_value = 10003},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayPrivateOrderId,
                         .kind = SignedInteger,
                         .signed_value = 20003},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayExtId,
                         .kind = SignedInteger,
                         .signed_value = 79},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayClientCode,
                         .kind = Text,
                         .text = "CL001"},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdaySessId,
                         .kind = SignedInteger,
                         .signed_value = 321},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayIsinId,
                         .kind = SignedInteger,
                         .signed_value = 1001},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayLoginFrom,
                         .kind = Text,
                         .text = "trader_a"},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayComment,
                         .kind = Text,
                         .text = "currentday-order"},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayPrice,
                         .kind = Text,
                         .text = "102250"},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayPublicAmount,
                         .kind = SignedInteger,
                         .signed_value = 7},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayPublicAmountRest,
                         .kind = SignedInteger,
                         .signed_value = 7},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayPrivateAmount,
                         .kind = SignedInteger,
                         .signed_value = 7},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayPrivateAmountRest,
                         .kind = SignedInteger,
                         .signed_value = 6},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayXstatus,
                         .kind = SignedInteger,
                         .signed_value = 13},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayXstatus2,
                         .kind = SignedInteger,
                         .signed_value = 130},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayDir,
                         .kind = SignedInteger,
                         .signed_value = 2},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayPublicAction,
                         .kind = SignedInteger,
                         .signed_value = 1},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayPrivateAction,
                         .kind = SignedInteger,
                         .signed_value = 1},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayMoment,
                         .kind = SignedInteger,
                         .signed_value = 1700000004},
                        {.field_code = FieldCode::kFortsUserorderbookReplOrdersCurrentdayMomentNs,
                         .kind = UnsignedInteger,
                         .unsigned_value = 11},
                    },
            },
            {
                .table_code = kFortsUserorderbookReplInfoCurrentday,
                .rev = 8,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsUserorderbookReplInfoCurrentdayPublicationState,
                         .kind = SignedInteger,
                         .signed_value = 1},
                        {.field_code = FieldCode::kFortsUserorderbookReplInfoCurrentdayTradesRev,
                         .kind = SignedInteger,
                         .signed_value = 1001},
                        {.field_code = FieldCode::kFortsUserorderbookReplInfoCurrentdayTradesLifenum,
                         .kind = SignedInteger,
                         .signed_value = 7},
                        {.field_code = FieldCode::kFortsUserorderbookReplInfoCurrentdayServerTime,
                         .kind = SignedInteger,
                         .signed_value = 1700000002},
                    },
            },
        };
    case kFortsTradeRepl:
        return {
            {
                .table_code = kFortsTradeReplOrdersLog,
                .rev = 9,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogPublicOrderId,
                         .kind = SignedInteger,
                         .signed_value = 10003},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogPrivateOrderId,
                         .kind = SignedInteger,
                         .signed_value = 20003},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogExtId,
                         .kind = SignedInteger,
                         .signed_value = 79},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogClientCode, .kind = Text, .text = "CL001"},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogSessId,
                         .kind = SignedInteger,
                         .signed_value = 321},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogIsinId,
                         .kind = SignedInteger,
                         .signed_value = 1001},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogLoginFrom, .kind = Text, .text = "trader_a"},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogComment, .kind = Text, .text = "trade-delta"},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogPrice, .kind = Text, .text = "102500"},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogPublicAmount,
                         .kind = SignedInteger,
                         .signed_value = 7},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogPublicAmountRest,
                         .kind = SignedInteger,
                         .signed_value = 5},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogPrivateAmount,
                         .kind = SignedInteger,
                         .signed_value = 7},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogPrivateAmountRest,
                         .kind = SignedInteger,
                         .signed_value = 4},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogIdDeal,
                         .kind = SignedInteger,
                         .signed_value = 9001},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogXstatus,
                         .kind = SignedInteger,
                         .signed_value = 21},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogXstatus2,
                         .kind = SignedInteger,
                         .signed_value = 210},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogDir,
                         .kind = SignedInteger,
                         .signed_value = 2},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogPublicAction,
                         .kind = SignedInteger,
                         .signed_value = 2},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogPrivateAction,
                         .kind = SignedInteger,
                         .signed_value = 2},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogMoment,
                         .kind = SignedInteger,
                         .signed_value = 1700000005},
                        {.field_code = FieldCode::kFortsTradeReplOrdersLogMomentNs,
                         .kind = UnsignedInteger,
                         .unsigned_value = 12},
                    },
            },
            {
                .table_code = kFortsTradeReplUserDeal,
                .rev = 10,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsTradeReplUserDealIdDeal,
                         .kind = SignedInteger,
                         .signed_value = 9001},
                        {.field_code = FieldCode::kFortsTradeReplUserDealSessId,
                         .kind = SignedInteger,
                         .signed_value = 321},
                        {.field_code = FieldCode::kFortsTradeReplUserDealIsinId,
                         .kind = SignedInteger,
                         .signed_value = 1001},
                        {.field_code = FieldCode::kFortsTradeReplUserDealPrice, .kind = Text, .text = "102500"},
                        {.field_code = FieldCode::kFortsTradeReplUserDealXamount,
                         .kind = SignedInteger,
                         .signed_value = 2},
                        {.field_code = FieldCode::kFortsTradeReplUserDealPublicOrderIdBuy,
                         .kind = SignedInteger,
                         .signed_value = 7777},
                        {.field_code = FieldCode::kFortsTradeReplUserDealPublicOrderIdSell,
                         .kind = SignedInteger,
                         .signed_value = 10003},
                        {.field_code = FieldCode::kFortsTradeReplUserDealPrivateOrderIdBuy,
                         .kind = SignedInteger,
                         .signed_value = 0},
                        {.field_code = FieldCode::kFortsTradeReplUserDealPrivateOrderIdSell,
                         .kind = SignedInteger,
                         .signed_value = 20003},
                        {.field_code = FieldCode::kFortsTradeReplUserDealCodeBuy, .kind = Text, .text = "MM001"},
                        {.field_code = FieldCode::kFortsTradeReplUserDealCodeSell, .kind = Text, .text = "CL001"},
                        {.field_code = FieldCode::kFortsTradeReplUserDealCommentBuy,
                         .kind = Text,
                         .text = "maker-fill"},
                        {.field_code = FieldCode::kFortsTradeReplUserDealCommentSell,
                         .kind = Text,
                         .text = "trade-delta"},
                        {.field_code = FieldCode::kFortsTradeReplUserDealLoginBuy, .kind = Text, .text = "mm_bot"},
                        {.field_code = FieldCode::kFortsTradeReplUserDealLoginSell, .kind = Text, .text = "trader_a"},
                        {.field_code = FieldCode::kFortsTradeReplUserDealMoment,
                         .kind = SignedInteger,
                         .signed_value = 1700000006},
                        {.field_code = FieldCode::kFortsTradeReplUserDealMomentNs,
                         .kind = UnsignedInteger,
                         .unsigned_value = 13},
                    },
            },
            {
                .table_code = kFortsTradeReplHeartbeat,
                .rev = 11,
                .fields =
                    {
                        {.field_code = FieldCode::kFortsTradeReplHeartbeatServerTime,
                         .kind = Timestamp,
                         .unsigned_value = 1700000007},
                    },
            },
        };
    default:
        return {};
    }
}

const FakeFieldValue* find_field(const FakeMessageScript& message, FieldCode code) {
    for (const auto& field : message.fields) {
        if (field.field_code == code) {
            return &field;
        }
    }
    return nullptr;
}

FakeFieldValue* find_field(FakeMessageScript& message, FieldCode code) {
    for (auto& field : message.fields) {
        if (field.field_code == code) {
            return &field;
        }
    }
    return nullptr;
}

bool fake_flag(Option name) {
    const auto* value = option(name);
    return value != nullptr && *value != '\0' && std::string_view(value) != "0";
}

bool persistent_order_session() {
    return fake_flag(Option::PersistentOrderSession);
}

std::uint64_t fol_runner_moment_ns() {
    const auto now =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();
    return static_cast<std::uint64_t>(
        now - ((fol_runner_profile == "stale" || fol_runner_profile == "quiet") ? 31'000'000'000LL : 0));
}

std::vector<FakeMessageScript> script_for_stream(StreamCode stream_code) {
    auto script = base_script_for_stream(stream_code);
    if (stream_code == kFullOrderLogStreamCode) {
        using enum FieldCode;
        using enum FakeValueKind;
        script = {{.table_code = TableCode::kFortsTradeReplOrdersLog}};
        const auto session = scenario.session_id         ? scenario.session_id
                             : option(Option::SessionId) ? std::strtoll(option(Option::SessionId), nullptr, 10)
                                                         : 321;
        for (std::int64_t side = 1; side <= 2; ++side)
            script.push_back(
                {.table_code = TableCode::kFortsUserorderbookReplOrders,
                 .rev = 20 + side,
                 .fields = {
                     {.field_code = kFortsUserorderbookReplOrdersReplId, .signed_value = 9000 + side},
                     {.field_code = kFortsUserorderbookReplOrdersReplRev, .signed_value = 20 + side},
                     {.field_code = kFortsUserorderbookReplOrdersPublicOrderId, .signed_value = 9000 + side},
                     {.field_code = kFortsUserorderbookReplOrdersIsinId, .signed_value = 1001},
                     {.field_code = kFortsUserorderbookReplOrdersSessId,
                      .signed_value = session - static_cast<int>(fol_runner_wrong_session)},
                     {.field_code = kFortsUserorderbookReplOrdersPublicAmountRest, .signed_value = side == 1 ? 7 : 9},
                     {.field_code = kFortsUserorderbookReplOrdersDir, .signed_value = side},
                     {.field_code = kFortsUserorderbookReplOrdersPrice,
                      .kind = Text,
                      .text = side == 1 ? (fol_runner_profile == "invalid" ? "102700" : "102500") : "102600"}}});
        if (!fol_runner_profile.empty())
            for (auto& row : script)
                if (row.table_code == TableCode::kFortsUserorderbookReplOrders)
                    row.fields.push_back({.field_code = kFortsUserorderbookReplOrdersMomentNs,
                                          .kind = UnsignedInteger,
                                          .unsigned_value = fol_runner_moment_ns()});
        script.push_back({.table_code = TableCode::kFortsUserorderbookReplInfo,
                          .rev = 22,
                          .fields = {{.field_code = kFortsUserorderbookReplInfoTradesRev, .signed_value = 22},
                                     {.field_code = kFortsUserorderbookReplInfoTradesLifenum, .signed_value = 7},
                                     {.field_code = kFortsUserorderbookReplInfoPublicationState, .signed_value = 1}}});
        return script;
    }
    if (stream_code == StreamCode::kFortsRefdataRepl && fake_flag(Option::FullOrderLogRefdata)) {
        using enum FieldCode;
        using enum FakeValueKind;
        for (auto& row : script)
            if (row.table_code == TableCode::kFortsRefdataReplInstr2matchingMap) {
                row.fields.push_back({.field_code = kFortsRefdataReplInstr2matchingMapReplId, .signed_value = 3});
                row.fields.push_back({.field_code = kFortsRefdataReplInstr2matchingMapReplRev, .signed_value = 3});
            } else if (row.table_code == TableCode::kFortsRefdataReplFutInstruments) {
                row.fields.push_back({.field_code = kFortsRefdataReplFutInstrumentsReplId, .signed_value = 2001});
                row.fields.push_back({.field_code = kFortsRefdataReplFutInstrumentsReplRev, .signed_value = row.rev});
            }
        script.push_back(
            {.table_code = TableCode::kFortsRefdataReplFutVcb,
             .rev = 4,
             .fields = {{.field_code = kFortsRefdataReplFutVcbReplId, .signed_value = 4},
                        {.field_code = kFortsRefdataReplFutVcbReplRev, .signed_value = 4},
                        {.field_code = kFortsRefdataReplFutVcbBaseContractId, .signed_value = 500},
                        {.field_code = kFortsRefdataReplFutVcbBaseContractCode, .kind = Text, .text = "RTS"},
                        {.field_code = kFortsRefdataReplFutVcbCurr, .kind = Text, .text = "RUB"},
                        {.field_code = kFortsRefdataReplFutVcbBoardMd, .kind = Text, .text = "RFUD"}}});
    }
    if (stream_code == StreamCode::kFortsRefdataRepl &&
        (fol_runner_profile == "deals-wire" || fol_runner_profile == "matrix-dtc" ||
         fol_runner_profile == "matrix-dtc-recovery")) {
        using enum FieldCode;
        using enum TableCode;
        const auto now = static_cast<std::uint64_t>(std::time(nullptr));
        for (auto& row : script) {
            if (row.table_code == kFortsRefdataReplSession && fol_runner_profile == "deals-wire") {
                find_field(row, kFortsRefdataReplSessionBegin)->unsigned_value = now - 60;
                find_field(row, kFortsRefdataReplSessionEnd)->unsigned_value = now + 3600;
            }
            if (row.table_code == kFortsRefdataReplFutInstruments)
                row.fields.push_back({.field_code = kFortsRefdataReplFutInstrumentsStepPriceCurr,
                                      .kind = FakeValueKind::Text,
                                      .text = "12.5"});
            if (row.table_code == kFortsRefdataReplFutSessContents)
                row.fields.push_back({.field_code = kFortsRefdataReplFutSessContentsStepPriceCurr,
                                      .kind = FakeValueKind::Text,
                                      .text = "12.5"});
        }
    }
    if (stream_code == StreamCode::kFortsRefdataRepl && fake_flag(Option::FullOrderLogRefdata) &&
        full_refdata_count > 1) {
        const auto first = *std::find_if(script.begin(), script.end(), [](const auto& row) {
            return row.table_code == TableCode::kFortsRefdataReplFutSessContents;
        });
        for (std::uint64_t i = 1; i < full_refdata_count; ++i) {
            auto row = first;
            row.rev += i;
            find_field(row, FieldCode::kFortsRefdataReplFutSessContentsReplId)->signed_value = 100000 + i;
            find_field(row, FieldCode::kFortsRefdataReplFutSessContentsReplRev)->signed_value = row.rev;
            find_field(row, FieldCode::kFortsRefdataReplFutSessContentsIsinId)->signed_value = 1001 + i;
            script.push_back(std::move(row));
        }
    }
    if (stream_code == StreamCode::kFortsRefdataRepl && fake_flag(Option::FullOrderLogMultiMatching)) {
        using enum FieldCode;
        using enum FakeValueKind;
        auto second = *std::find_if(script.begin(), script.end(), [](const auto& row) {
            return row.table_code == TableCode::kFortsRefdataReplFutSessContents;
        });
        find_field(second, kFortsRefdataReplFutSessContentsReplId)->signed_value = 3102;
        find_field(second, kFortsRefdataReplFutSessContentsIsinId)->signed_value = 2002;
        find_field(second, kFortsRefdataReplFutSessContentsBaseContractCode)->text = "MX";
        script.push_back(std::move(second));
        script.push_back(
            {.table_code = TableCode::kFortsRefdataReplFutVcb,
             .rev = 5,
             .fields = {{.field_code = kFortsRefdataReplFutVcbReplId, .signed_value = 5},
                        {.field_code = kFortsRefdataReplFutVcbReplRev, .signed_value = 5},
                        {.field_code = kFortsRefdataReplFutVcbBaseContractId, .signed_value = 501},
                        {.field_code = kFortsRefdataReplFutVcbBaseContractCode, .kind = Text, .text = "MX"},
                        {.field_code = kFortsRefdataReplFutVcbCurr, .kind = Text, .text = "RUB"},
                        {.field_code = kFortsRefdataReplFutVcbBoardMd, .kind = Text, .text = "RFUD"}}});
        script.push_back(
            {.table_code = TableCode::kFortsRefdataReplInstr2matchingMap,
             .rev = 5,
             .fields = {{.field_code = kFortsRefdataReplInstr2matchingMapReplId, .signed_value = 5},
                        {.field_code = kFortsRefdataReplInstr2matchingMapReplRev, .signed_value = 5},
                        {.field_code = kFortsRefdataReplInstr2matchingMapBaseContractId, .signed_value = 501},
                        {.field_code = kFortsRefdataReplInstr2matchingMapMatchingId, .signed_value = 4}}});
    }
    if (stream_code == StreamCode::kFortsRefdataRepl) {
        script.push_back({.table_code = TableCode::kFortsRefdataReplSysMessages,
                          .rev = 24,
                          .fields = {{.field_code = FieldCode::kFortsRefdataReplSysMessagesReplId,
                                      .kind = FakeValueKind::SignedInteger,
                                      .signed_value = 24},
                                     {.field_code = FieldCode::kFortsRefdataReplSysMessagesReplRev,
                                      .kind = FakeValueKind::SignedInteger,
                                      .signed_value = 24},
                                     {.field_code = FieldCode::kFortsRefdataReplSysMessagesReplAct,
                                      .kind = FakeValueKind::SignedInteger,
                                      .signed_value = 0},
                                     {.field_code = FieldCode::kFortsRefdataReplSysMessagesMsgId,
                                      .kind = FakeValueKind::SignedInteger,
                                      .signed_value = 1},
                                     {.field_code = FieldCode::kFortsRefdataReplSysMessagesLangCode,
                                      .kind = FakeValueKind::Text,
                                      .text = "EN"},
                                     {.field_code = FieldCode::kFortsRefdataReplSysMessagesTypeId,
                                      .kind = FakeValueKind::SignedInteger,
                                      .signed_value = 1},
                                     {.field_code = FieldCode::kFortsRefdataReplSysMessagesText,
                                      .kind = FakeValueKind::Text,
                                      .text = "Certification test service message"},
                                     {.field_code = FieldCode::kFortsRefdataReplSysMessagesMessageBody,
                                      .kind = FakeValueKind::Text,
                                      .text = "TEST exchange service is online"}}});
    }

    using enum FieldCode;
    using enum TableCode;

    // Explicit opt-in for the runtime text-boundary test. Default observer and
    // host fixtures remain ASCII, including their session_data_ready messages.
    if (fake_flag(Option::Cp1251Text)) {
        for (auto& message : script) {
            if (message.table_code == kFortsRefdataReplFutInstruments) {
                message.fields.push_back({.field_code = kFortsRefdataReplFutInstrumentsName,
                                          .kind = FakeValueKind::Text,
                                          .text = "\xd4\xfc\xfe\xf7\xe5\xf0\xf1\xed\xfb\xe9 "
                                                  "\xea\xee\xed\xf2\xf0\xe0\xea\xf2 ALRS-12.26"});
            }
            if (auto* value = find_field(message, kFortsAggrReplSysEventsMessage)) {
                value->text = "\xd1\xe5\xf1\xf1\xe8\xff";
            }
        }
    }

    if (stream_code == StreamCode::kFortsTradeRepl) {
        if (fake_flag(Option::MissingTradeOrder)) {
            std::erase_if(script, [](const auto& message) {
                return message.table_code == kFortsTradeReplOrdersLog ||
                       message.table_code == kFortsTradeReplMultilegOrdersLog;
            });
        }
        if (fake_flag(Option::FlatTradeReplay) && !fake_flag(Option::RestartFilled)) {
            std::erase_if(script, [](const auto& message) {
                return message.table_code == kFortsTradeReplUserDeal ||
                       message.table_code == kFortsTradeReplUserMultilegDeal;
            });
        }
        // Lifecycle evidence is sourced from TRADE orders_log. Keep the
        // concrete fake's fill/cancel transitions on that surface; the
        // USERORDERBOOK flags below independently exercise the TEST census.
        if (fake_flag(Option::FullFill) || fake_flag(Option::CancelledOrder) || g_cancel_after_cleanup) {
            for (auto& message : script) {
                if (message.table_code != kFortsTradeReplOrdersLog &&
                    message.table_code != kFortsTradeReplMultilegOrdersLog) {
                    continue;
                }
                const auto public_rest_field = message.table_code == kFortsTradeReplMultilegOrdersLog
                                                   ? kFortsTradeReplMultilegOrdersLogPublicAmountRest
                                                   : kFortsTradeReplOrdersLogPublicAmountRest;
                const auto private_rest_field = message.table_code == kFortsTradeReplMultilegOrdersLog
                                                    ? kFortsTradeReplMultilegOrdersLogPrivateAmountRest
                                                    : kFortsTradeReplOrdersLogPrivateAmountRest;
                const auto public_action_field = message.table_code == kFortsTradeReplMultilegOrdersLog
                                                     ? kFortsTradeReplMultilegOrdersLogPublicAction
                                                     : kFortsTradeReplOrdersLogPublicAction;
                const auto private_action_field = message.table_code == kFortsTradeReplMultilegOrdersLog
                                                      ? kFortsTradeReplMultilegOrdersLogPrivateAction
                                                      : kFortsTradeReplOrdersLogPrivateAction;
                if (auto* public_rest = find_field(message, public_rest_field)) {
                    public_rest->signed_value = 0;
                }
                if (auto* private_rest = find_field(message, private_rest_field)) {
                    private_rest->signed_value = 0;
                }
                const auto action = fake_flag(Option::FullFill) ? 2 : 0;
                if (auto* public_action = find_field(message, public_action_field)) {
                    public_action->signed_value = action;
                }
                if (auto* private_action = find_field(message, private_action_field)) {
                    private_action->signed_value = action;
                }
            }
        }
        if (fake_flag(Option::TradeIdentityConflict)) {
            for (std::size_t index = 0; index < script.size(); ++index) {
                const auto source = script[index];
                if (source.table_code != kFortsTradeReplOrdersLog &&
                    source.table_code != kFortsTradeReplMultilegOrdersLog) {
                    continue;
                }
                auto conflicting = source;
                const auto private_id_field = source.table_code == kFortsTradeReplMultilegOrdersLog
                                                  ? kFortsTradeReplMultilegOrdersLogPrivateOrderId
                                                  : kFortsTradeReplOrdersLogPrivateOrderId;
                if (auto* private_id = find_field(conflicting, private_id_field)) {
                    private_id->signed_value = 29999;
                }
                script.push_back(std::move(conflicting));
                break;
            }
        }
    }

    if (stream_code == StreamCode::kFortsAggrRepl) {
        if (fake_flag(Option::AggrEmpty)) {
            for (auto& message : script) {
                if (auto* volume = find_field(message, kFortsAggrReplOrdersAggrVolume))
                    volume->signed_value = 0;
            }
        }
        if (fake_flag(Option::AggrOneSided)) {
            std::erase_if(script, [](const auto& message) {
                const auto* direction = find_field(message, kFortsAggrReplOrdersAggrDir);
                return direction != nullptr && direction->signed_value == 2;
            });
        }
        if (fake_flag(Option::AggrCrossed)) {
            for (auto& message : script) {
                const auto* direction = find_field(message, kFortsAggrReplOrdersAggrDir);
                auto* price = find_field(message, kFortsAggrReplOrdersAggrPrice);
                if (direction == nullptr || price == nullptr) {
                    continue;
                }
                price->text = direction->signed_value == 1 ? "102750" : "102500";
            }
        }
        if (fake_flag(Option::AggrMultiInstrument)) {
            const auto original = script;
            for (const auto& source : original) {
                FakeMessageScript other = source;
                const auto* direction = find_field(source, kFortsAggrReplOrdersAggrDir);
                if (direction == nullptr)
                    continue;
                if (auto* isin = find_field(other, kFortsAggrReplOrdersAggrIsinId)) {
                    isin->signed_value = 2002;
                }
                if (auto* price = find_field(other, kFortsAggrReplOrdersAggrPrice)) {
                    price->text = direction->signed_value == 1 ? "10000000" : "10001000";
                }
                if (auto* repl = find_field(other, kFortsAggrReplOrdersAggrReplId)) {
                    repl->signed_value += 100;
                }
                script.push_back(std::move(other));
            }
        }
        if (fake_flag(Option::AggrNegativeUnrelated)) {
            const auto source = std::ranges::find_if(
                script, [](const auto& message) { return message.table_code == TableCode::kFortsAggrReplOrdersAggr; });
            if (source != script.end()) {
                auto unrelated = *source;
                if (auto* isin = find_field(unrelated, kFortsAggrReplOrdersAggrIsinId))
                    isin->signed_value = 2002;
                if (auto* repl = find_field(unrelated, kFortsAggrReplOrdersAggrReplId))
                    repl->signed_value = 9302;
                if (auto* rev = find_field(unrelated, kFortsAggrReplOrdersAggrReplRev))
                    rev->signed_value = 93;
                if (auto* price = find_field(unrelated, kFortsAggrReplOrdersAggrPrice))
                    price->text = "-100.50000";
                script.push_back(std::move(unrelated));
            }
        }
    } else if (stream_code == StreamCode::kFortsRefdataRepl) {
        if (fake_flag(Option::MissingInstrument)) {
            std::erase_if(script, [](const auto& message) {
                return message.table_code == kFortsRefdataReplFutInstruments ||
                       message.table_code == kFortsRefdataReplFutSessContents;
            });
        }
    } else if (stream_code == StreamCode::kFortsSessionstateRepl) {
        if (fake_flag(Option::MissingSession)) {
            for (auto& message : script) {
                if (auto* sess = find_field(message, kFortsSessionstateReplSessionStateSessId)) {
                    sess->signed_value = 999;
                }
            }
        }
        if (fake_flag(Option::ScheduledSession) || fake_flag(Option::NontradableSession)) {
            for (auto& message : script) {
                if (auto* state = find_field(message, kFortsSessionstateReplSessionStatePublicState)) {
                    state->signed_value = 0;
                }
            }
        } else if (fake_flag(Option::SuspendedSession)) {
            for (auto& message : script) {
                if (auto* state = find_field(message, kFortsSessionstateReplSessionStatePublicState)) {
                    state->signed_value = 2;
                }
            }
        } else if (fake_flag(Option::CompletedSession)) {
            for (auto& message : script) {
                if (auto* state = find_field(message, kFortsSessionstateReplSessionStatePublicState)) {
                    state->signed_value = 4;
                }
            }
        }
    } else if (stream_code == StreamCode::kFortsInstrumentstateRepl) {
        if (fake_flag(Option::MissingInstrument)) {
            for (auto& message : script) {
                if (auto* isin = find_field(message, kFortsInstrumentstateReplInstrumentStateIsinId)) {
                    isin->signed_value = 999999;
                }
            }
        }
        if (fake_flag(Option::NontradableInstrument)) {
            for (auto& message : script) {
                if (auto* state = find_field(message, kFortsInstrumentstateReplInstrumentStatePublicState)) {
                    state->signed_value = 0;
                }
            }
        }
    } else if (stream_code == StreamCode::kFortsPartRepl) {
        if (fake_flag(Option::MissingLimits)) {
            for (auto& message : script) {
                if (auto* limits_set = find_field(message, kFortsPartReplPartLimitsSet)) {
                    limits_set->signed_value = 0;
                }
            }
        }
        if (fake_flag(Option::WrongLimitClient) || fake_flag(Option::ClientShapedUnmatched)) {
            for (auto& message : script) {
                if (auto* client = find_field(message, kFortsPartReplPartClientCode)) {
                    client->text = fake_flag(Option::ClientShapedUnmatched) ? "other !" : "OTHER";
                }
            }
        }
    } else if (stream_code == StreamCode::kFortsPosRepl) {
        if (fake_flag(Option::FreshPosAnchor)) {
            for (auto& message : script) {
                if (auto* rev = find_field(message, kFortsPosReplInfoTradesRev))
                    rev->signed_value = 91;
                if (auto* life = find_field(message, kFortsPosReplInfoTradesLifenum))
                    life->signed_value = 8;
            }
        }
        if (fake_flag(Option::MissingPosition)) {
            std::erase_if(script, [](const auto& message) { return message.table_code == kFortsPosReplPosition; });
        } else if (fake_flag(Option::ZeroPosition)) {
            for (auto& message : script) {
                if (auto* position = find_field(message, kFortsPosReplPositionXpos)) {
                    position->signed_value = 0;
                }
            }
        }
        if (fake_flag(Option::WrongPositionAccountType)) {
            for (auto& message : script) {
                if (auto* account_type = find_field(message, kFortsPosReplPositionAccountType)) {
                    account_type->signed_value = 1;
                }
            }
        }
    } else if (stream_code == StreamCode::kFortsUserorderbookRepl) {
        if (fake_flag(Option::MissingOrder)) {
            std::erase_if(script, [](const auto& message) {
                return message.table_code == kFortsUserorderbookReplOrdersCurrentday;
            });
        }
        if (fake_flag(Option::ActiveOrderAltExtId)) {
            for (auto& message : script) {
                if (message.table_code != kFortsUserorderbookReplOrdersCurrentday) {
                    continue;
                }
                if (auto* ext_id = find_field(message, kFortsUserorderbookReplOrdersCurrentdayExtId)) {
                    ext_id->signed_value = 877;
                }
            }
        }
        if (fake_flag(Option::FullFill) || fake_flag(Option::CancelledOrder) || g_cancel_after_cleanup) {
            for (auto& message : script) {
                if (message.table_code != kFortsUserorderbookReplOrdersCurrentday) {
                    continue;
                }
                if (auto* public_rest = find_field(message, kFortsUserorderbookReplOrdersCurrentdayPublicAmountRest)) {
                    public_rest->signed_value = 0;
                }
                if (auto* private_rest =
                        find_field(message, kFortsUserorderbookReplOrdersCurrentdayPrivateAmountRest)) {
                    private_rest->signed_value = 0;
                }
                const auto action = fake_flag(Option::FullFill) ? 2 : 0;
                if (auto* public_action = find_field(message, kFortsUserorderbookReplOrdersCurrentdayPublicAction)) {
                    public_action->signed_value = action;
                }
                if (auto* private_action = find_field(message, kFortsUserorderbookReplOrdersCurrentdayPrivateAction)) {
                    private_action->signed_value = action;
                }
            }
        }
        if (fake_flag(Option::IdentityConflict)) {
            for (std::size_t index = 0; index < script.size(); ++index) {
                const auto source = script[index];
                if (source.table_code != kFortsUserorderbookReplOrdersCurrentday) {
                    continue;
                }
                auto conflicting = source;
                if (auto* private_id = find_field(conflicting, kFortsUserorderbookReplOrdersCurrentdayPrivateOrderId)) {
                    private_id->signed_value = 29999;
                }
                script.push_back(std::move(conflicting));
                break;
            }
        }
        if (fake_flag(Option::UserorderbookPeriodicRefresh)) {
            // Keep regular table descriptors in the negotiated scheme so the
            // refresh can address them by table index without adding initial
            // rows to the ordinary fixture replay.
            script.push_back({.table_code = kFortsUserorderbookReplOrders, .rev = 9});
            script.push_back({.table_code = kFortsUserorderbookReplMultilegOrders, .rev = 10});
        }
    }
    if (const auto* client_override =
            scenario.client_code.empty() ? option(Option::ClientCode) : scenario.client_code.c_str();
        client_override != nullptr) {
        const std::string replacement(client_override);
        const std::array client_fields = {
            kFortsPartReplPartClientCode,
            kFortsPosReplPositionClientCode,
            kFortsUserorderbookReplOrdersCurrentdayClientCode,
            kFortsTradeReplOrdersLogClientCode,
            kFortsTradeReplUserDealCodeBuy,
            kFortsTradeReplUserDealCodeSell,
        };
        for (auto& message : script) {
            for (const auto field_code : client_fields) {
                if (auto* field = find_field(message, field_code)) {
                    if ((fake_flag(Option::WrongLimitClient) || fake_flag(Option::ClientShapedUnmatched)) &&
                        field_code == kFortsPartReplPartClientCode) {
                        continue;
                    }
                    field->text = replacement;
                }
            }
        }
    }
    if (persistent_order_session()) {
        const auto* ext_text = option(Option::ExtId);
        const auto ext_id = ext_text == nullptr ? std::int64_t{79} : std::strtoll(ext_text, nullptr, 10);
        const auto order_id_delta = g_persistent_order_epoch == 0
                                        ? std::int64_t{0}
                                        : static_cast<std::int64_t>(g_persistent_order_epoch - 1U) * 100;
        for (auto& message : script) {
            if (stream_code == StreamCode::kFortsTradeRepl && message.table_code == kFortsTradeReplOrdersLog) {
                if (auto* public_id = find_field(message, kFortsTradeReplOrdersLogPublicOrderId))
                    public_id->signed_value += order_id_delta;
                if (auto* private_id = find_field(message, kFortsTradeReplOrdersLogPrivateOrderId))
                    private_id->signed_value += order_id_delta;
                if (auto* ext = find_field(message, kFortsTradeReplOrdersLogExtId))
                    ext->signed_value = ext_id;
                if (auto* moment = find_field(message, kFortsTradeReplOrdersLogMoment))
                    moment->signed_value += static_cast<std::int64_t>(g_persistent_order_epoch);
                message.rev += g_persistent_order_epoch;
            }
            if (stream_code == StreamCode::kFortsUserorderbookRepl &&
                message.table_code == kFortsUserorderbookReplOrdersCurrentday) {
                if (auto* public_id = find_field(message, kFortsUserorderbookReplOrdersCurrentdayPublicOrderId))
                    public_id->signed_value += order_id_delta;
                if (auto* private_id = find_field(message, kFortsUserorderbookReplOrdersCurrentdayPrivateOrderId))
                    private_id->signed_value += order_id_delta;
                if (auto* ext = find_field(message, kFortsUserorderbookReplOrdersCurrentdayExtId))
                    ext->signed_value = ext_id;
                message.rev += g_persistent_order_epoch;
            }
            if (fake_flag(Option::ForceTradeTerminal) &&
                (stream_code == StreamCode::kFortsTradeRepl || stream_code == StreamCode::kFortsUserorderbookRepl)) {
                message.rev += 1000;
            }
        }
    }
    if (fake_flag(Option::RegularRecoveredOrder) && stream_code == StreamCode::kFortsTradeRepl) {
        for (auto& row : script) {
            if (fake_flag(Option::RestartFilled) && row.table_code == kFortsTradeReplUserDeal) {
                find_field(row, kFortsTradeReplUserDealPublicOrderIdSell)->signed_value = 20003;
                find_field(row, kFortsTradeReplUserDealPrivateOrderIdSell)->signed_value = 20003;
                find_field(row, kFortsTradeReplUserDealXamount)->signed_value = 1;
                row.fields.push_back({.field_code = kFortsTradeReplUserDealExtIdSell,
                                      .kind = FakeValueKind::SignedInteger,
                                      .signed_value = 79});
            }
            if (row.table_code != kFortsTradeReplOrdersLog)
                continue;
            find_field(row, kFortsTradeReplOrdersLogPublicOrderId)->signed_value =
                find_field(row, kFortsTradeReplOrdersLogPrivateOrderId)->signed_value;
            find_field(row, kFortsTradeReplOrdersLogPrice)->text =
                fake_flag(Option::FirstOrderFilled) ? "112000" : "103000";
            const bool terminal = g_cancel_after_cleanup || fake_flag(Option::CancelledOrder);
            for (auto code : {kFortsTradeReplOrdersLogPublicAmount, kFortsTradeReplOrdersLogPrivateAmount})
                find_field(row, code)->signed_value = 1;
            for (auto code : {kFortsTradeReplOrdersLogPublicAmountRest, kFortsTradeReplOrdersLogPrivateAmountRest,
                              kFortsTradeReplOrdersLogPublicAction, kFortsTradeReplOrdersLogPrivateAction})
                find_field(row, code)->signed_value = terminal ? 0 : 1;
            if (fake_flag(Option::RestartFilled) ||
                (fake_flag(Option::FirstOrderFilled) && fake_flag(Option::FullFill))) {
                for (auto code : {kFortsTradeReplOrdersLogPublicAmountRest, kFortsTradeReplOrdersLogPrivateAmountRest})
                    find_field(row, code)->signed_value = 0;
                for (auto code : {kFortsTradeReplOrdersLogPublicAction, kFortsTradeReplOrdersLogPrivateAction})
                    find_field(row, code)->signed_value = 2;
            }
        }
    }
    if (fake_flag(Option::UserbookOnlyOrder) && stream_code == StreamCode::kFortsUserorderbookRepl)
        for (auto& row : script) {
            if (row.table_code != kFortsUserorderbookReplOrdersCurrentday)
                continue;
            find_field(row, kFortsUserorderbookReplOrdersCurrentdayPublicOrderId)->signed_value = 10009;
            find_field(row, kFortsUserorderbookReplOrdersCurrentdayPrivateOrderId)->signed_value = 20009;
            if (auto* ext = find_field(row, kFortsUserorderbookReplOrdersCurrentdayExtId))
                ext->signed_value = 89;
            else
                row.fields.push_back({.field_code = kFortsUserorderbookReplOrdersCurrentdayExtId,
                                      .kind = FakeValueKind::SignedInteger,
                                      .signed_value = 89});
        }
    if (fake_flag(Option::UserbookOnlyOrder) && stream_code == StreamCode::kFortsUserorderbookRepl) {
        auto found = std::ranges::find_if(
            script, [](const auto& row) { return row.table_code == kFortsUserorderbookReplOrdersCurrentday; });
        if (found != script.end()) {
            FakeMessageScript regular{.table_code = kFortsUserorderbookReplOrders, .rev = 107};
            for (const auto& value : found->fields) {
                const auto native_fields = moex::plaza2::test::server_schema_fields(found->table_code);
                const auto source = std::ranges::find_if(
                    native_fields, [&](const auto& field) { return field.field_code == value.field_code; });
                if (source == native_fields.end())
                    continue;
                for (const auto& target : moex::plaza2::generated::FieldsForTable(regular.table_code))
                    if (source->field_name == target.field_name) {
                        auto copy = value;
                        copy.field_code = target.field_code;
                        regular.fields.push_back(std::move(copy));
                        break;
                    }
            }
            regular.fields.push_back({.field_code = kFortsUserorderbookReplOrdersReplId,
                                      .kind = FakeValueKind::SignedInteger,
                                      .signed_value = 20009});
            regular.fields.push_back({.field_code = kFortsUserorderbookReplOrdersReplRev,
                                      .kind = FakeValueKind::SignedInteger,
                                      .signed_value = regular.rev});
            regular.fields.push_back({.field_code = kFortsUserorderbookReplOrdersReplAct,
                                      .kind = FakeValueKind::SignedInteger,
                                      .signed_value = 0});
            script.push_back(std::move(regular));
        }
    }
    const auto scenario_day = scenario.session_id ? std::to_string(scenario.session_id) : "";
    if (const auto* value = scenario_day.empty() ? option(Option::SessionId) : scenario_day.c_str()) {
        const auto day = std::strtoll(value, nullptr, 10);
        constexpr std::array session_fields{FieldCode::kFortsRefdataReplSessionSessId,
                                            FieldCode::kFortsRefdataReplFutSessContentsSessId,
                                            FieldCode::kFortsSessionstateReplSessionStateSessId,
                                            FieldCode::kFortsInstrumentstateReplSysEventsSessId,
                                            FieldCode::kFortsAggrReplSysEventsSessId,
                                            FieldCode::kFortsDealsReplDealSessId};
        for (auto& message : script)
            for (const auto field : session_fields)
                if (auto* decoded = find_field(message, field))
                    decoded->signed_value = day;
    }
    if (scenario.suppress_initial_orders)
        std::erase_if(script, [](const auto& row) {
            return row.table_code == TableCode::kFortsTradeReplOrdersLog ||
                   row.table_code == TableCode::kFortsTradeReplUserDeal ||
                   row.table_code == TableCode::kFortsUserorderbookReplOrdersCurrentday ||
                   row.table_code == TableCode::kFortsUserorderbookReplOrders;
        });
    if (scenario.zero_position)
        for (auto& row : script)
            if (auto* field = find_field(row, FieldCode::kFortsPosReplPositionXpos))
                field->signed_value = 0;
    if (fake_flag(Option::AggrWrongSession))
        for (auto& message : script)
            if (auto* field = find_field(message, FieldCode::kFortsAggrReplSysEventsSessId))
                --field->signed_value;
    if (!fol_runner_profile.empty() &&
        (stream_code == StreamCode::kFortsTradeRepl || stream_code == StreamCode::kFortsUserorderbookRepl)) {
        const auto table = stream_code == StreamCode::kFortsTradeRepl ? kFortsTradeReplOrdersLog
                                                                      : kFortsUserorderbookReplOrdersCurrentday;
        std::erase_if(script, [&](const auto& row) { return row.table_code == table; });
        for (const auto& fol_runner_order : fol_runner_orders) {
            if (!fol_runner_order.present)
                continue;
            const auto base = base_script_for_stream(stream_code);
            auto row = *std::ranges::find_if(base, [&](const auto& value) { return value.table_code == table; });
            row.rev += static_cast<std::int64_t>(fol_runner_order.revision);
            for (auto& field : row.fields) {
                if (const auto* d = FindFieldByCode(field.field_code); d && d->field_name == "replID")
                    field.signed_value = fol_runner_order.id;
                switch (field.field_code) {
                case kFortsTradeReplOrdersLogPublicOrderId:
                case kFortsUserorderbookReplOrdersCurrentdayPublicOrderId:
                    field.signed_value = fol_runner_order.id - 10000;
                    break;
                case kFortsTradeReplOrdersLogPrivateOrderId:
                case kFortsUserorderbookReplOrdersCurrentdayPrivateOrderId:
                    field.signed_value = fol_runner_order.id;
                    break;
                case kFortsTradeReplOrdersLogExtId:
                case kFortsUserorderbookReplOrdersCurrentdayExtId:
                    field.signed_value = fol_runner_order.ext_id;
                    break;
                case kFortsTradeReplOrdersLogClientCode:
                case kFortsUserorderbookReplOrdersCurrentdayClientCode:
                    field.text = "BRK1C01";
                    break;
                case kFortsTradeReplOrdersLogLoginFrom:
                case kFortsUserorderbookReplOrdersCurrentdayLoginFrom:
                    field.text = "fol-offline-owner";
                    break;
                case kFortsTradeReplOrdersLogPrice:
                case kFortsUserorderbookReplOrdersCurrentdayPrice:
                    field.text = fol_runner_order.price;
                    break;
                case kFortsTradeReplOrdersLogPublicAmount:
                case kFortsTradeReplOrdersLogPrivateAmount:
                case kFortsUserorderbookReplOrdersCurrentdayPublicAmount:
                case kFortsUserorderbookReplOrdersCurrentdayPrivateAmount:
                    field.signed_value = fol_runner_order.amount;
                    break;
                case kFortsTradeReplOrdersLogDir:
                case kFortsUserorderbookReplOrdersCurrentdayDir:
                    field.signed_value = fol_runner_order.dir;
                    break;
                case kFortsTradeReplOrdersLogPublicAmountRest:
                case kFortsTradeReplOrdersLogPrivateAmountRest:
                case kFortsUserorderbookReplOrdersCurrentdayPublicAmountRest:
                case kFortsUserorderbookReplOrdersCurrentdayPrivateAmountRest:
                    field.signed_value =
                        fol_runner_order.cancelled || fol_runner_order.filled ? 0 : fol_runner_order.amount;
                    break;
                case kFortsTradeReplOrdersLogPublicAction:
                case kFortsTradeReplOrdersLogPrivateAction:
                case kFortsUserorderbookReplOrdersCurrentdayPublicAction:
                case kFortsUserorderbookReplOrdersCurrentdayPrivateAction:
                    field.signed_value = fol_runner_order.filled ? 2 : fol_runner_order.cancelled ? 0 : 1;
                    break;
                case kFortsTradeReplOrdersLogIdDeal:
                    field.signed_value = 0;
                    break;
                case kFortsTradeReplOrdersLogMoment:
                case kFortsUserorderbookReplOrdersCurrentdayMoment:
                    field.signed_value += static_cast<std::int64_t>(fol_runner_order.revision);
                    break;
                default:
                    break;
                }
            }
            script.push_back(std::move(row));
            if (fol_runner_profile == "matrix-dtc" && stream_code == StreamCode::kFortsTradeRepl &&
                fol_runner_order.filled) {
                auto deal = *std::ranges::find_if(
                    base, [](const auto& value) { return value.table_code == kFortsTradeReplUserDeal; });
                deal.rev = 10000 + static_cast<std::int64_t>(fol_runner_order.revision);
                find_field(deal, kFortsTradeReplUserDealIdDeal)->signed_value = 90000 + fol_runner_order.ext_id;
                find_field(deal, kFortsTradeReplUserDealXamount)->signed_value = fol_runner_order.amount;
                find_field(deal, kFortsTradeReplUserDealPrice)->text = fol_runner_order.price;
                find_field(deal, kFortsTradeReplUserDealPublicOrderIdBuy)->signed_value = fol_runner_order.id - 10000;
                find_field(deal, kFortsTradeReplUserDealPrivateOrderIdBuy)->signed_value = fol_runner_order.id;
                find_field(deal, kFortsTradeReplUserDealPrivateOrderIdSell)->signed_value = 0;
                find_field(deal, kFortsTradeReplUserDealCodeBuy)->text = "BRK1C01";
                find_field(deal, kFortsTradeReplUserDealLoginBuy)->text = "fol-offline-owner";
                const auto seconds = std::time(nullptr);
                find_field(deal, kFortsTradeReplUserDealMoment)->signed_value = seconds;
                find_field(deal, kFortsTradeReplUserDealMomentNs)->unsigned_value =
                    static_cast<std::uint64_t>(seconds) * 1'000'000'000 + 123'000'000;
                deal.fields.push_back({.field_code = kFortsTradeReplUserDealExtIdBuy,
                                       .kind = FakeValueKind::SignedInteger,
                                       .signed_value = fol_runner_order.ext_id});
                script.push_back(std::move(deal));
            }
        }
    }
    std::erase_if(script, [](const auto& row) { return row.table_code == scenario.omitted_schema_table; });
    return script;
}

bool raw_ordlog(std::string_view settings) {
    return settings.starts_with("p2repl://FORTS_ORDLOG_REPL_MATCH") && settings.ends_with(";tables=orders_log");
}

StreamCode stream_code_from_settings(std::string_view settings) {
    if (raw_ordlog(settings))
        return kFullOrderLogStreamCode;
    if (settings.starts_with("p2ordbook://FORTS_ORDLOG_REPL") &&
        settings.find(";snapshot=FORTS_ORDBOOK_REPL") != std::string_view::npos)
        return kFullOrderLogStreamCode;
    if (settings.find(std::string_view{"FORTS_AGGR5_REPL"}) != std::string_view::npos ||
        settings.find(std::string_view{"FORTS_AGGR20_REPL"}) != std::string_view::npos ||
        settings.find(std::string_view{"FORTS_AGGR50_REPL"}) != std::string_view::npos) {
        return StreamCode::kFortsAggrRepl;
    }
    for (const auto& descriptor : StreamDescriptors()) {
        if (settings.find(descriptor.stream_name) != std::string_view::npos) {
            return descriptor.stream_code;
        }
    }
    return static_cast<StreamCode>(0);
}

bool relative_scheme_path_forbidden(std::string_view settings) {
    if (option(Option::CgateRequireAbsoluteScheme) == nullptr) {
        return false;
    }
    return settings.find(std::string_view{"|FILE|scheme/forts_scheme.ini|"}) != std::string_view::npos;
}

bool emit_clear_deleted_inside_transaction() {
    const auto* value = option(Option::CgateClearDeletedInsideTransaction);
    return value != nullptr && *value != '\0' && std::string_view(value) != "0";
}

bool emit_unknown_clear_deleted_table() {
    const auto* value = option(Option::CgateClearDeletedUnknownTable);
    return value != nullptr && *value != '\0' && std::string_view(value) != "0";
}

std::array<std::byte, sizeof(std::uint32_t) + sizeof(std::int64_t) + sizeof(std::uint32_t)>
make_clear_deleted_payload(std::uint32_t table_idx, std::int64_t table_rev, std::uint32_t flags) {
    std::array<std::byte, sizeof(std::uint32_t) + sizeof(std::int64_t) + sizeof(std::uint32_t)> payload{};
    std::memcpy(payload.data(), &table_idx, sizeof(table_idx));
    std::memcpy(payload.data() + sizeof(table_idx), &table_rev, sizeof(table_rev));
    std::memcpy(payload.data() + sizeof(table_idx) + sizeof(table_rev), &flags, sizeof(flags));
    return payload;
}

std::unique_ptr<OwnedScheme> build_scheme_for_messages(const std::vector<FakeMessageScript>& script,
                                                       std::vector<MessagePlan>* plans, bool native_widths = false) {
    auto scheme = std::make_unique<OwnedScheme>();
    plans->clear();
    auto schema_messages = script;
    if (native_widths) {
        std::vector<TableCode> seen;
        std::erase_if(schema_messages, [&](const auto& row) {
            if (std::find(seen.begin(), seen.end(), row.table_code) != seen.end())
                return true;
            seen.push_back(row.table_code);
            return false;
        });
    }
    if (!script.empty()) {
        const auto* first = FindTableByCode(script.front().table_code);
        for (const auto& table : TablesForStream(static_cast<StreamCode>(first->stream_id)))
            if (std::none_of(schema_messages.begin(), schema_messages.end(),
                             [&](const auto& row) { return row.table_code == table.table_code; }))
                schema_messages.push_back({.table_code = table.table_code});
    }
    plans->reserve(schema_messages.size());

    std::erase_if(schema_messages, [](const auto& row) { return row.table_code == scenario.omitted_schema_table; });

    for (std::size_t index = 0; index < schema_messages.size(); ++index) {
        const auto& message_script = schema_messages[index];
        const auto* table = FindTableByCode(message_script.table_code);
        if (table == nullptr) {
            return {};
        }

        auto message = std::make_unique<OwnedMessage>();
        message->name = std::string(table->table_name);
        if (table->stream_id == static_cast<std::uint32_t>(scenario.unrecognized_schema_stream))
            message->name = "unrecognized_" + message->name;
        message->desc.id = static_cast<std::uint32_t>(table->table_code);
        message->desc.name = message->name.data();
        message->desc.align = 1;

        MessagePlan plan;
        plan.msg_index = index;
        plan.table_code = message_script.table_code;
        plan.message_name = message->name;

        std::size_t offset = 0;
        const bool spectra912_session = scenario.spectra912_refdata_schema &&
                                        message_script.table_code == TableCode::kFortsRefdataReplFutSessContents;
        const bool spectra912_instruments = scenario.spectra912_refdata_schema &&
                                            message_script.table_code == TableCode::kFortsRefdataReplFutInstruments;
        const auto server_fields = spectra912_session ? moex::plaza2::test::spectra912_future_session_schema()
                                   : spectra912_instruments
                                       ? moex::plaza2::test::spectra912_future_instruments_schema()
                                       : moex::plaza2::test::server_schema_fields(message_script.table_code);
        for (const auto& descriptor : server_fields) {
            const auto* field = &descriptor;
            if (field == nullptr) {
                return {};
            }

            auto owned_field = std::make_unique<OwnedField>();
            owned_field->name = std::string(field->field_name);
            owned_field->type_token = std::string(field->type_token);
            if (field->field_code == scenario.mutated_schema_field) {
                if (scenario.omit_schema_field)
                    owned_field->name = "removed_" + owned_field->name;
                if (!scenario.schema_field_type.empty())
                    owned_field->type_token = scenario.schema_field_type;
            }
            owned_field->desc.id = static_cast<std::uint32_t>(field->field_code);
            if (table->table_name == "orders_aggr" && field->field_name == "price") {
                if (fake_flag(Option::SchemeMissingPrice))
                    owned_field->name = "removed_price";
                if (fake_flag(Option::SchemeRetypePrice))
                    owned_field->type_token = "i8";
            }
            owned_field->desc.name = owned_field->name.data();
            if (table->table_name == "orders_aggr" && field->field_name == "price" &&
                fake_flag(Option::SchemeRetypePrice))
                owned_field->type_token = "i8";
            owned_field->desc.type = owned_field->type_token.data();
            const bool captured = field->native_offset != std::numeric_limits<std::size_t>::max();
            owned_field->desc.size =
                captured ? field->storage_size_bytes : size_for_value_class(field->value_class, field->type_token);
            if ((native_widths || message_script.table_code == TableCode::kFortsDealsReplDeal) &&
                field->storage_size_bytes != 0)
                owned_field->desc.size = field->storage_size_bytes;
            if (message_script.table_code == TableCode::kFortsDealsReplDeal &&
                field->field_code == FieldCode::kFortsDealsReplDealMomentNs && fake_flag(Option::DealsBadScheme))
                ++owned_field->desc.size;
            if (captured)
                offset = field->native_offset;
            owned_field->desc.offset = offset;

            plan.fields.push_back({
                .field_code = field->field_code,
                .value_class = field->value_class,
                .offset = offset,
                .size = owned_field->desc.size,
                .type_token = std::string(field->type_token),
            });

            offset += owned_field->desc.size;
            message->fields.push_back(std::move(owned_field));
        }

        const auto native_size = spectra912_session ? moex::plaza2::test::kSpectra912FutureSessionRowSize
                                 : spectra912_instruments
                                     ? moex::plaza2::test::kSpectra912FutureInstrumentsRowSize
                                     : moex::plaza2::test::server_schema_row_size(message_script.table_code);
        offset = std::max(offset, native_size);
        if (fake_flag(Option::SchemeExtraTable)) {
            auto field = std::make_unique<OwnedField>();
            field->name = "future_field";
            field->type_token = "c8";
            field->desc.name = field->name.data();
            field->desc.type = field->type_token.data();
            field->desc.size = 9;
            field->desc.offset = offset;
            offset += 9;
            message->fields.push_back(std::move(field));
        }
        for (std::size_t field_index = 0; field_index < message->fields.size(); ++field_index) {
            message->fields[field_index]->desc.next =
                field_index + 1 < message->fields.size() ? &message->fields[field_index + 1]->desc : nullptr;
        }

        message->desc.size = offset;
        message->desc.num_fields = message->fields.size();
        message->desc.fields = message->fields.empty() ? nullptr : &message->fields.front()->desc;
        plan.row_size = offset;

        plans->push_back(std::move(plan));
        scheme->messages.push_back(std::move(message));
    }

    if (fake_flag(Option::SchemeExtraTable)) {
        auto extra = std::make_unique<OwnedMessage>();
        extra->name = "future_server_table";
        extra->desc.name = extra->name.data();
        extra->desc.size = 1;
        scheme->messages.insert(scheme->messages.begin(), std::move(extra));
        for (auto& plan : *plans)
            ++plan.msg_index;
    }
    for (std::size_t index = 0; index < scheme->messages.size(); ++index) {
        scheme->messages[index]->desc.next =
            index + 1 < scheme->messages.size() ? &scheme->messages[index + 1]->desc : nullptr;
    }

    scheme->desc.num_messages = scheme->messages.size();
    scheme->desc.messages = scheme->messages.empty() ? nullptr : &scheme->messages.front()->desc;
    return scheme;
}

// The fake reads the same client INIs that CGate receives. Selection is not
// inferred from the expected URL: changing a file changes the negotiated schema.
using ClientTables = std::map<std::string, std::vector<std::pair<std::string, std::string>>>;
bool read_client_schema(std::string_view settings, std::string_view key, std::string_view group,
                        std::vector<std::string>& names, ClientTables& tables) {
    const auto prefix = ";" + std::string(key) + "=|FILE|";
    const auto begin = settings.find(prefix);
    if (begin == std::string_view::npos || settings.find(prefix, begin + 1) != std::string_view::npos)
        return false;
    const auto value = settings.substr(begin + prefix.size());
    const auto separator = value.find('|');
    if (separator == std::string_view::npos || value.substr(separator + 1, value.find(';') - separator - 1) != group)
        return false;
    std::ifstream input(std::string(value.substr(0, separator)));
    if (!input)
        return false;
    bool selected = false, found = false;
    const auto initial_size = names.size();
    std::string line, table_name;
    while (std::getline(input, line)) {
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos)
            continue;
        line = line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
        if (line.starts_with('[')) {
            selected = line == "[dbscheme:" + std::string(group) + "]";
            found = found || selected;
            const auto table_prefix = "[table:" + std::string(group) + ":";
            table_name = line.starts_with(table_prefix) && line.ends_with(']')
                             ? line.substr(table_prefix.size(), line.size() - table_prefix.size() - 1)
                             : "";
        } else if (selected && line.starts_with("table=")) {
            auto name = line.substr(6);
            if (name.empty() || std::find(names.begin(), names.end(), name) != names.end())
                return false;
            names.push_back(std::move(name));
        } else if (!table_name.empty() && line.starts_with("field=")) {
            const auto comma = line.find(',');
            if (comma == std::string::npos)
                return false;
            tables[table_name].emplace_back(line.substr(6, comma - 6),
                                            line.substr(comma + 1, line.find(',', comma + 1) - comma - 1));
        }
    }
    return input.eof() && found && names.size() > initial_size;
}

// Model the vendor tables= contract rather than exposing every fixture table.
// Schema indices are negotiated again after filtering; product decoders must
// use this descriptor's indices, not generated/full-server table ordinals.
bool filter_listener_tables(FakeListener& listener) {
    std::optional<std::string_view> requested;
    auto parameters = std::string_view(listener.settings);
    while (!parameters.empty()) {
        const auto end = parameters.find(';');
        const auto parameter = parameters.substr(0, end);
        if (parameter.starts_with("tables=")) {
            if (requested)
                return false;
            requested = parameter.substr(7);
        }
        if (end == std::string_view::npos)
            break;
        parameters.remove_prefix(end + 1);
    }
    std::vector<std::string> client_tables;
    ClientTables client_fields;
    if (listener.stream_code == kFullOrderLogStreamCode && !raw_ordlog(listener.settings)) {
        if (requested ||
            !read_client_schema(listener.settings, "online.scheme", "ORDLOG", client_tables, client_fields) ||
            !read_client_schema(listener.settings, "snapshot.scheme", "OrdBook", client_tables, client_fields))
            return false;
        listener.tables_filtered = true;
    } else if (!requested)
        return true;
    if (requested && (requested->empty() || listener.settings.find(";scheme=") != std::string::npos))
        return false;
    listener.tables_filtered = true;
    std::vector<std::string_view> names;
    for (const auto& name : client_tables)
        names.push_back(name);
    auto remaining = requested.value_or("");
    while (requested) {
        const auto end = remaining.find(',');
        const auto name = remaining.substr(0, end);
        if (name.empty() || std::find(names.begin(), names.end(), name) != names.end() ||
            (!(raw_ordlog(listener.settings) && name == "orders_log") &&
             std::none_of(TablesForStream(listener.stream_code).begin(), TablesForStream(listener.stream_code).end(),
                          [&](const auto& table) { return table.table_name == name; })))
            return false;
        names.push_back(name);
        if (end == std::string_view::npos)
            break;
        remaining.remove_prefix(end + 1);
    }
    const auto selected = [&](std::string_view name) {
        return std::find(names.begin(), names.end(), name) != names.end();
    };
    std::erase_if(listener.scheme->messages, [&](const auto& message) { return !selected(message->name); });
    std::erase_if(listener.message_plans, [&](const auto& plan) { return !selected(plan.message_name); });
    if (!client_tables.empty())
        std::ranges::sort(listener.scheme->messages, {}, [&](const auto& message) {
            return std::find(names.begin(), names.end(), message->name) - names.begin();
        });
    for (std::size_t index = 0; index < listener.scheme->messages.size(); ++index) {
        auto& message = listener.scheme->messages[index];
        if (!client_tables.empty()) {
            const auto fields = client_fields.find(message->name);
            if (fields == client_fields.end() || fields->second.empty())
                return false;
            std::erase_if(message->fields, [&](const auto& field) {
                const auto* original = FindFieldByCode(static_cast<FieldCode>(field->desc.id));
                const auto declared = std::ranges::find_if(fields->second, [&](const auto& entry) {
                    return entry.first == (original ? original->field_name : field->name);
                });
                if (declared == fields->second.end())
                    return true;
                if (static_cast<FieldCode>(field->desc.id) != scenario.mutated_schema_field) {
                    field->type_token = declared->second;
                    field->desc.type = field->type_token.data();
                }
                return false;
            });
            for (std::size_t i = 0; i < message->fields.size(); ++i)
                message->fields[i]->desc.next =
                    i + 1 < message->fields.size() ? &message->fields[i + 1]->desc : nullptr;
            message->desc.num_fields = message->fields.size();
            message->desc.fields = message->fields.empty() ? nullptr : &message->fields.front()->desc;
            for (auto& plan : listener.message_plans)
                if (plan.message_name == message->name)
                    std::erase_if(plan.fields, [&](const auto& field) {
                        return std::ranges::none_of(message->fields, [&](const auto& kept) {
                            return kept->desc.id == static_cast<std::uint32_t>(field.field_code);
                        });
                    });
        }
        message->desc.next =
            index + 1 < listener.scheme->messages.size() ? &listener.scheme->messages[index + 1]->desc : nullptr;
        for (auto& plan : listener.message_plans)
            if (plan.message_name == message->name)
                plan.msg_index = index;
    }
    listener.scheme->desc.num_messages = listener.scheme->messages.size();
    listener.scheme->desc.messages =
        listener.scheme->messages.empty() ? nullptr : &listener.scheme->messages.front()->desc;
    return true;
}

const MessagePlan* find_message_plan(const FakeListener& listener, TableCode table_code) {
    for (const auto& plan : listener.message_plans) {
        if (plan.table_code == table_code) {
            return &plan;
        }
    }
    return nullptr;
}

void write_field_value(std::vector<std::byte>& buffer, const FieldPlan& plan, const FakeFieldValue& value) {
    auto* dest = buffer.data() + plan.offset;
    switch (plan.value_class) {
    case ValueClass::kSignedInteger:
        write_scalar(dest, value.signed_value, plan.size);
        break;
    case ValueClass::kUnsignedInteger:
        write_scalar(dest, value.unsigned_value, plan.size);
        break;
    case ValueClass::kFixedString:
    case ValueClass::kDecimal:
    case ValueClass::kFloatingPoint: {
        if (plan.type_token == "d16.5" || plan.type_token == "d16.8") {
            const auto write_decimal = [&](const auto& encoded) {
                std::memset(dest, 0, plan.size);
                if (encoded && plan.size == encoded->size())
                    std::memcpy(dest, encoded->data(), encoded->size());
            };
            if (plan.type_token == "d16.5")
                write_decimal(encode_d16_5(value.text));
            else
                write_decimal(encode_decimal<8>(value.text));
            break;
        }
        std::memset(dest, 0, plan.size);
        const auto copy_size = std::min(plan.size == 0 ? 0U : plan.size - 1, value.text.size());
        if (copy_size > 0) {
            std::memcpy(dest, value.text.data(), copy_size);
        }
        break;
    }
    case ValueClass::kTimestamp: {
        const auto timestamp = make_cg_time(value.unsigned_value);
        write_scalar(dest, timestamp, plan.size);
        break;
    }
    case ValueClass::kBinary:
        std::memset(dest, 0, plan.size);
        break;
    }
}

std::vector<std::byte> encode_message_payload(const MessagePlan& plan, const FakeMessageScript& message) {
    std::vector<std::byte> buffer(plan.row_size);
    std::memset(buffer.data(), 0, buffer.size());
    // Unscripted decimals still carry a valid vendor BCD zero value.
    for (const auto& field : plan.fields)
        if (field.type_token == "d16.5" || field.type_token == "d16.8")
            write_field_value(buffer, field, {.text = "0"});

    for (const auto& scripted_field : message.fields) {
        for (const auto& plan_field : plan.fields) {
            if (plan_field.field_code == scripted_field.field_code) {
                write_field_value(buffer, plan_field, scripted_field);
                break;
            }
        }
    }

    return buffer;
}

std::uint32_t emit_simple_message(FakeListener& listener, std::uint32_t type, void* data = nullptr,
                                  std::size_t data_size = 0) {
    CgMsg message{
        .type = type,
        .data_size = data_size,
        .data = data,
        .owner_id = 0,
    };
    return listener.callback(listener.connection, &listener, &message, listener.callback_data);
}

std::uint32_t emit_stream_message(FakeListener& listener, const FakeMessageScript& message) {
    const auto* plan = find_message_plan(listener, message.table_code);
    if (plan == nullptr) {
        // Filtered-out rows never arrive on the native subscription.
        return listener.tables_filtered ? kCgErrOk : kCgErrIncorrectState;
    }
    if (plan->revision_floor && message.rev < *plan->revision_floor)
        return kCgErrOk;

    if (message.table_code == TableCode::kFortsPosReplInfo && listener.connection)
        for (const auto& field : message.fields)
            if (field.field_code == FieldCode::kFortsPosReplInfoTradesLifenum && field.signed_value > 0)
                listener.connection->trade_lifenum = static_cast<std::uint32_t>(field.signed_value);

    auto payload = encode_message_payload(*plan, message);
    CgMsgStreamData stream_data{
        .type = kCgMsgStreamData,
        .data_size = payload.size(),
        .data = payload.data(),
        .owner_id = 0,
        .msg_index = plan->msg_index,
        .msg_id = static_cast<std::uint32_t>(message.table_code),
        .msg_name = plan->message_name.c_str(),
        .rev = message.rev,
        .num_nulls = 0,
        .nulls = nullptr,
        .user_id = 0,
    };
    if (listener.stream_code == kFullOrderLogStreamCode &&
        message.table_code == TableCode::kFortsUserorderbookReplOrders &&
        (fake_flag(Option::FullOrderLogSnapshotShortRow) || fol_runner_profile == "short-snapshot"))
        --stream_data.data_size;
    return listener.callback(listener.connection, &listener, &stream_data, listener.callback_data);
}

std::uint32_t emit_reply_message(FakeListener& listener, const FakeReply& reply) {
    CgMsgData message{
        .type = reply.timed_out ? kCgMsgP2MqTimeout : kCgMsgData,
        .data_size = reply.payload.size(),
        .data = const_cast<std::byte*>(reply.payload.data()),
        .owner_id = 0,
        .msg_index = 0,
        .msg_id = reply.message_id,
        .msg_name = reply.message_name.c_str(),
        .user_id = reply.user_id,
        .addr = nullptr,
        .ref_msg = nullptr,
    };
    return listener.callback(listener.connection, &listener, &message, listener.callback_data);
}

#include "fake_fol_risk_streams.hpp"

std::uint32_t emit_script(FakeListener& listener) {
    if (is_fol_risk_stream(listener.stream_code))
        return emit_fol_risk_snapshot(listener);
    const auto script = script_for_stream(listener.stream_code);
    if (fake_flag(Option::SchemeExtraTable) && !listener.tables_filtered) {
        std::byte byte{};
        CgMsgStreamData extra{
            .type = kCgMsgStreamData, .data_size = 1, .data = &byte, .msg_index = 0, .msg_name = "future_server_table"};
        if (auto error = listener.callback(listener.connection, &listener, &extra, listener.callback_data); error)
            return error;
    }

    if (script.empty()) {
        return kCgErrOk;
    }

    const std::string replstate = "lifenum=7;rev.private_state=1";
    if (const auto result = emit_simple_message(listener, kCgMsgP2replReplState, const_cast<char*>(replstate.c_str()),
                                                replstate.size() + 1);
        result != kCgErrOk) {
        return result;
    }

    CgDataLifeNum lifenum{
        .life_number = listener.stream_code == StreamCode::kFortsDealsRepl && scenario.deals_server_lifenum
                           ? scenario.deals_server_lifenum
                       : (fake_flag(Option::FreshPosAnchor) || (listener.stream_code == StreamCode::kFortsRefdataRepl &&
                                                                fake_flag(Option::RefdataOnlyNewGeneration)))
                           ? 8u
                           : 7u,
        .flags = 0,
    };
    // TRADE negotiates LifeNum before OPEN; an equal requested epoch emits no notification.
    // The native DEALS callback-order scenario also delivers its only LifeNum
    // from cg_lsn_open, before OPEN. A second notification here would hide a
    // bridge that discarded or reset the pending value during OPEN.
    if (listener.stream_code != StreamCode::kFortsTradeRepl &&
        !(listener.stream_code == StreamCode::kFortsDealsRepl &&
          (fake_flag(Option::DealsLifeNumBeforeOpen) ||
           (scenario.omit_anchored_deals_lifenum && listener.open_settings.find("lifenum=") != std::string::npos))))
        if (const auto result = emit_simple_message(listener, kCgMsgP2replLifenum, &lifenum, sizeof(lifenum));
            result != kCgErrOk)
            return result;

    if (listener.stream_code == StreamCode::kFortsAggrRepl && fake_flag(Option::AggrClearOnBootstrap)) {
        for (const auto& plan : listener.message_plans) {
            auto clear = make_clear_deleted_payload(static_cast<std::uint32_t>(plan.msg_index),
                                                    std::numeric_limits<std::int64_t>::max(), 8);
            if (const auto result = emit_simple_message(listener, kCgMsgP2replClearDeleted, clear.data(), clear.size());
                result != kCgErrOk)
                return result;
        }
    }

    const bool unframed = listener.stream_code == kFullOrderLogStreamCode &&
                          (fake_flag(Option::FullOrderLogSnapshotNoTransactions) || fol_runner_profile == "unframed" ||
                           fol_runner_profile == "short-snapshot" || fol_runner_profile == "unframed-online");
    if (const auto result = unframed ? kCgErrOk : emit_simple_message(listener, kCgMsgTnBegin); result != kCgErrOk) {
        return result;
    }
    if (emit_clear_deleted_inside_transaction() && !listener.message_plans.empty()) {
        auto clear_deleted =
            make_clear_deleted_payload(emit_unknown_clear_deleted_table() ? 999U : 0U, script.front().rev, 0);
        if (const auto result =
                emit_simple_message(listener, kCgMsgP2replClearDeleted, clear_deleted.data(), clear_deleted.size());
            result != kCgErrOk) {
            return result;
        }
    }
    for (const auto& message : script) {
        if (listener.stream_code == kFullOrderLogStreamCode && fake_flag(Option::FullOrderLogConsumesInfo) &&
            message.table_code == TableCode::kFortsUserorderbookReplInfo)
            continue; // The real composite uses info for binding without delivering an application row.
        if (fake_flag(Option::UserorderbookPeriodicRefresh) &&
            (message.table_code == TableCode::kFortsUserorderbookReplOrders ||
             message.table_code == TableCode::kFortsUserorderbookReplMultilegOrders)) {
            continue;
        }
        if (const auto result = emit_stream_message(listener, message); result != kCgErrOk) {
            return result;
        }
    }
    if (listener.stream_code == StreamCode::kFortsTradeRepl) {
        for (std::uint32_t i = 0; i < scenario.heartbeat_replay_rows; ++i) {
            const auto revision = std::int64_t{10000} + i;
            FakeMessageScript heartbeat{
                .table_code = TableCode::kFortsTradeReplHeartbeat,
                .rev = revision,
                .fields = {{.field_code = FieldCode::kFortsTradeReplHeartbeatReplId, .signed_value = revision},
                           {.field_code = FieldCode::kFortsTradeReplHeartbeatReplRev, .signed_value = revision},
                           {.field_code = FieldCode::kFortsTradeReplHeartbeatServerTime,
                            .kind = FakeValueKind::UnsignedInteger,
                            .unsigned_value = std::uint64_t{1700000000} + i}}};
            if (const auto result = emit_stream_message(listener, heartbeat); result != kCgErrOk)
                return result;
        }
    }
    // Bootstrap barriers expose the actual decoded rows without their commit
    // or ONLINE proof. Tests complete the same callback transaction explicitly.
    if ((listener.stream_code == StreamCode::kFortsRefdataRepl && fake_flag(Option::RefdataPauseBeforeCommit)) ||
        (listener.stream_code == StreamCode::kFortsSessionstateRepl &&
         fake_flag(Option::SessionstatePauseBeforeCommit)))
        return kCgErrOk;
    if (const auto result = unframed ? kCgErrOk : emit_simple_message(listener, kCgMsgTnCommit); result != kCgErrOk) {
        return result;
    }
    if (listener.stream_code == StreamCode::kFortsRefdataRepl && fake_flag(Option::RefdataPauseBeforeOnline))
        return kCgErrOk;
    if (const auto result = emit_simple_message(listener, kCgMsgP2replOnline); result != kCgErrOk) {
        return result;
    }
    if (listener.stream_code == kFullOrderLogStreamCode &&
        (fake_flag(Option::FullOrderLogUnframedOnlineRow) || fol_runner_profile == "unframed-online")) {
        if (const auto result = emit_stream_message(listener, script.front()); result != kCgErrOk)
            return result;
    }
    if (listener.stream_code == kFullOrderLogStreamCode && !unframed) {
        if (const auto result = emit_simple_message(listener, kCgMsgTnBegin); result != kCgErrOk)
            return result;
        if (const auto result = emit_simple_message(listener, kCgMsgTnCommit); result != kCgErrOk)
            return result;
    }
    if (listener.stream_code == StreamCode::kFortsDealsRepl) {
        // The snapshot trade above is historical. Only these later committed
        // rows may become live ticks at the DTC boundary.
        if (const auto result = emit_simple_message(listener, kCgMsgTnBegin); result != kCgErrOk)
            return result;
        for (std::int64_t i = 1; i <= 2; ++i) {
            auto row = script.front();
            row.rev += i;
            find_field(row, FieldCode::kFortsDealsReplDealReplId)->signed_value += i;
            find_field(row, FieldCode::kFortsDealsReplDealReplRev)->signed_value += i;
            find_field(row, FieldCode::kFortsDealsReplDealIdDeal)->signed_value += i;
            find_field(row, FieldCode::kFortsDealsReplDealMomentNs)->unsigned_value += i;
            if (const auto result = emit_stream_message(listener, row); result != kCgErrOk)
                return result;
        }
        if (const auto result = emit_simple_message(listener, kCgMsgTnCommit); result != kCgErrOk)
            return result;
    }
    if (listener.stream_code == StreamCode::kFortsAggrRepl && !fake_flag(Option::AggrSnapshotReadyOnly)) {
        // A current session_data_ready event is a separate transaction after
        // Online. The bridge must not promote the bootstrap sys_events row.
        if (const auto result = emit_simple_message(listener, kCgMsgTnBegin); result != kCgErrOk) {
            return result;
        }
        FakeMessageScript current_ready{
            .table_code = TableCode::kFortsAggrReplSysEvents,
            .rev = 24,
            .fields =
                {
                    {.field_code = FieldCode::kFortsAggrReplSysEventsReplId,
                     .kind = FakeValueKind::SignedInteger,
                     .signed_value = 2401},
                    {.field_code = FieldCode::kFortsAggrReplSysEventsReplRev,
                     .kind = FakeValueKind::SignedInteger,
                     .signed_value = 24},
                    {.field_code = FieldCode::kFortsAggrReplSysEventsReplAct,
                     .kind = FakeValueKind::SignedInteger,
                     .signed_value = 0},
                    {.field_code = FieldCode::kFortsAggrReplSysEventsEventType,
                     .kind = FakeValueKind::SignedInteger,
                     .signed_value = 1},
                    {.field_code = FieldCode::kFortsAggrReplSysEventsEventId,
                     .kind = FakeValueKind::SignedInteger,
                     .signed_value = 24},
                    {.field_code = FieldCode::kFortsAggrReplSysEventsSessId,
                     .kind = FakeValueKind::SignedInteger,
                     .signed_value = 321},
                    {.field_code = FieldCode::kFortsAggrReplSysEventsMessage,
                     .kind = FakeValueKind::Text,
                     .text = "session_data_ready"},
                    {.field_code = FieldCode::kFortsAggrReplSysEventsServerTime,
                     .kind = FakeValueKind::UnsignedInteger,
                     .unsigned_value = 1700000013},
                },
        };
        if (scenario.session_id)
            find_field(current_ready, FieldCode::kFortsAggrReplSysEventsSessId)->signed_value = scenario.session_id;
        if (const auto* value = option(Option::SessionId))
            find_field(current_ready, FieldCode::kFortsAggrReplSysEventsSessId)->signed_value =
                std::strtoll(value, nullptr, 10);
        if (fake_flag(Option::AggrWrongSession))
            --find_field(current_ready, FieldCode::kFortsAggrReplSysEventsSessId)->signed_value;
        if (const auto result = emit_stream_message(listener, current_ready); result != kCgErrOk) {
            return result;
        }
        return emit_simple_message(listener, kCgMsgTnCommit);
    }
    return kCgErrOk;
}

void detach_listener(FakeConnection* connection, FakeListener* listener) {
    if (connection == nullptr) {
        return;
    }
    std::erase(connection->listeners, listener);
}

} // namespace

#include <chrono>
#include "full_order_log_replay.hpp"

extern "C" {
const char* cg_err_getstr(std::uint32_t code) {
    return code ? "fake exact runtime error" : "OK";
}
std::uint32_t cg_env_getcomp_ver(const char*, int* major, int* minor, int* patch) {
    *major = 9;
    *minor = 9;
    *patch = 1853;
    return 0;
}

// Offline tests and D0 drive the actual dynamically loaded runtime callback bridge.
const char* moex_fake_cgate_runtime_v1() {
    return "moex_fake_cgate_runtime_v1";
}

std::uint32_t configure_fol_runner_fixture(std::string_view settings) {
    fol_runner_profile.clear();
    fol_runner_posts.clear();
    fol_runner_control.clear();
    fol_runner_dtc_ledger.clear();
    fol_runner_wrong_session = false;
    const auto begin = settings.find("ini=");
    if (begin == std::string_view::npos)
        return kCgErrOk;
    const auto value = settings.substr(begin + 4);
    const std::filesystem::path ini(value.substr(0, value.find(';')));
    std::ifstream input(ini);
    std::string line, profile;
    bool section{};
    while (std::getline(input, line)) {
        if (line.starts_with('['))
            section = line == "[moex-fake-fol-runner]";
        else if (section && line.starts_with("profile="))
            profile = line.substr(8);
        else if (section && line.starts_with("dtc-ledger="))
            fol_runner_dtc_ledger = line.substr(11);
    }
    if (profile.empty())
        return kCgErrOk;
    if (profile != "fresh" && profile != "stale" && profile != "quiet" && profile != "dead" && profile != "invalid" &&
        profile != "recovery" && profile != "deals-wire" && profile != "unframed" && profile != "short-snapshot" &&
        profile != "unframed-online" && profile != "matrix" && profile != "matrix-five" && profile != "matrix-dtc" &&
        profile != "matrix-dtc-recovery")
        return kCgErrInvalidArgument;
    scenario = {};
    scenario.spectra912_refdata_schema = true;
    scenario.zero_position = true;
    scenario.client_code = "BRK1C01";
    scenario.suppress_initial_orders = true;
    scenario.simulate_idle_wait = true;
    scenario.options[static_cast<std::size_t>(Option::FullOrderLogRefdata)] = "1";
    fol_runner_profile = profile;
    fol_runner_posts = ini.parent_path() / "fol-native-posts.log";
    fol_runner_control = ini.parent_path() / "fol-control";
    fol_runner_orders = {};
    fol_runner_orders[1].id = 20006;
    fol_runner_orders[1].ext_id = 101;
    fol_runner_reply_id = 20003;
    fol_matrix_next_id = 20003;
    fol_matrix_cancelled_count = 0;
    fol_matrix_bulk = MatrixBulk::Idle;
    fol_runner_order.present = profile == "recovery";
    if (profile == "matrix-dtc-recovery") {
        fol_runner_order = {.id = 20007, .ext_id = 102, .price = "102250", .present = true, .revision = 2};
        fol_matrix_next_id = 20008;
    }
    if (profile == "matrix-five")
        for (std::int32_t i = 0; i < 5; ++i)
            fol_runner_orders[i] = {.id = fol_matrix_next_id++, .ext_id = 100 + i, .present = true, .revision = 1};
    fol_runner_next_activity = {};
    return kCgErrOk;
}

std::uint32_t cg_env_open(const char* settings) {
    if (const auto result = configured_result(Option::EnvOpenResult); result != kCgErrOk)
        return result;
    if (settings == nullptr || *settings == '\0') {
        return kCgErrInvalidArgument;
    }
    if (const auto result = configure_fol_runner_fixture(settings); result != kCgErrOk)
        return result;
    g_env_open = true;
    ++g_env_open_count;
    return kCgErrOk;
}

std::uint32_t cg_env_close() {
    if (!g_env_open) {
        return kCgErrIncorrectState;
    }
    g_env_open = false;
    ++successful_closes[0];
    return kCgErrOk;
}

std::uint32_t cg_conn_new(const char* settings, void** connptr) {
    if (const auto result = configured_result(Option::ConnectionCreateResult); result != kCgErrOk)
        return result;
    if (!g_env_open || settings == nullptr || connptr == nullptr) {
        return !g_env_open ? kCgErrIncorrectState : kCgErrInvalidArgument;
    }
    auto* connection = new FakeConnection{};
    connection->settings = settings;
    last_connection_settings = settings;
    g_cancel_after_cleanup = false;
    g_persistent_order_epoch = 0;
    ++g_conn_new_count;
    *connptr = connection;
    return kCgErrOk;
}

std::uint32_t cg_conn_destroy(void* conn) {
    if (conn == nullptr) {
        return kCgErrInvalidArgument;
    }
    auto* connection = static_cast<FakeConnection*>(conn);
    for (auto* listener : connection->listeners) {
        if (listener != nullptr) {
            listener->connection = nullptr;
        }
    }
    g_cancel_after_cleanup = false;
    delete connection;
    return kCgErrOk;
}

std::uint32_t cg_conn_open(void* conn, const char*) {
    if (const auto result = configured_result(Option::ConnectionOpenResult); result != kCgErrOk)
        return result;
    if (!g_env_open || conn == nullptr) {
        return !g_env_open ? kCgErrIncorrectState : kCgErrInvalidArgument;
    }
    if (fake_flag(Option::ConnectionOpenFail) && !fol_runner_profile.empty()) {
        std::ifstream control(fol_runner_control);
        std::string action;
        // The session does not call cg_conn_process while its connection is down.
        if (std::getline(control, action) && action == "router-up") {
            clear_option(Option::ConnectionOpenFail);
            clear_option(Option::ConnectionError);
            std::filesystem::remove(fol_runner_control);
        }
    }
    auto* connection = static_cast<FakeConnection*>(conn);
    if (fake_flag(Option::ConnectionOpenFail)) {
        connection->state = kStateError;
        return kCgErrIncorrectState;
    }
    if (connection->state == kStateActive) {
        connection->state = kStateError;
        return kCgErrIncorrectState;
    }
    connection->state =
        (fake_flag(Option::ConnAsyncOpen) || fake_flag(Option::ConnHoldOpening)) ? kStateOpening : kStateActive;
    connection->script_emitted = false;
    connection->liveness_event_emitted = false;
    connection->userbook_periodic_clear_emitted = false;
    connection->userbook_periodic_info_emitted = false;
    connection->unrelated_aggr_update_emitted = false;
    return kCgErrOk;
}

std::uint32_t cg_conn_close(void* conn) {
    if (conn == nullptr) {
        return kCgErrInvalidArgument;
    }
    auto* connection = static_cast<FakeConnection*>(conn);
    connection->state = kStateClosed;
    ++successful_closes[1];
    return kCgErrOk;
}

std::uint32_t cg_conn_process(void* conn, std::uint32_t timeout_ms, void*) {
    last_process_timeout = timeout_ms;
    if (fake_flag(Option::ProcessTimeout))
        return kCgErrTimeout;
    if (const auto result = configured_result(Option::ProcessResult); result != kCgErrOk)
        return result;
    if (conn == nullptr) {
        return kCgErrInvalidArgument;
    }
    ++process_calls;
    auto* connection = static_cast<FakeConnection*>(conn);
    if (fol_matrix_bulk == MatrixBulk::Yield) {
        fol_matrix_bulk = MatrixBulk::Idle;
        return kCgErrTimeout;
    }
    if (!fol_runner_profile.empty()) {
        std::ifstream control(fol_runner_control);
        std::string profile;
        if (std::getline(control, profile) && profile == "capture-fail") {
            // Explicit offline fixture injection: an oversized capture control record.
            // Private channels continue normally so the real writer can cancel-drain.
            std::filesystem::remove(fol_runner_control);
            const std::string oversized(2 * 1024 * 1024, 'x');
            for (auto* listener : connection->listeners)
                if (listener && listener->stream_code == kFullOrderLogStreamCode)
                    return emit_simple_message(*listener, kCgMsgP2replReplState, const_cast<char*>(oversized.c_str()),
                                               oversized.size() + 1);
        }
        if (fol_runner_profile == "deals-wire" && (profile == "deal-stage" || profile == "deal-commit")) {
            std::filesystem::remove(fol_runner_control);
            for (auto* listener : connection->listeners) {
                if (!listener || listener->stream_code != StreamCode::kFortsDealsRepl)
                    continue;
                if (profile == "deal-commit")
                    return emit_simple_message(*listener, kCgMsgTnCommit);
                auto row = script_for_stream(StreamCode::kFortsDealsRepl).front();
                row.rev = 100;
                find_field(row, FieldCode::kFortsDealsReplDealReplId)->signed_value = 100;
                find_field(row, FieldCode::kFortsDealsReplDealReplRev)->signed_value = 100;
                find_field(row, FieldCode::kFortsDealsReplDealIdDeal)->signed_value = 9100;
                find_field(row, FieldCode::kFortsDealsReplDealXpos)->signed_value = 124;
                find_field(row, FieldCode::kFortsDealsReplDealXstatusBuy)->signed_value = 0x20000000000LL;
                find_field(row, FieldCode::kFortsDealsReplDealXstatusSell)->signed_value = 0x40000000000LL;
                if (const auto error = emit_simple_message(*listener, kCgMsgTnBegin))
                    return error;
                return emit_stream_message(*listener, row);
            }
            return kCgErrIncorrectState;
        }
        const auto set_fault = [&](Option option, bool enabled) {
            if (enabled)
                scenario.options[static_cast<std::size_t>(option)] = "1";
            else
                clear_option(option);
        };
        if (profile == "router-down" || profile == "router-up") {
            set_fault(Option::ConnectionOpenFail, profile == "router-down");
            set_fault(Option::ConnectionError, profile == "router-down");
            std::filesystem::remove(fol_runner_control);
            profile.clear();
        } else if (profile == "publisher-down" || profile == "publisher-up") {
            set_fault(Option::PublisherError, profile == "publisher-down");
            std::filesystem::remove(fol_runner_control);
            profile.clear();
        }
        if (profile == "fol-lifenum" || profile == "fol-clear" || profile == "trade-begin") {
            std::filesystem::remove(fol_runner_control);
            if (profile == "fol-lifenum")
                queued_events.push_back(
                    {.kind = fixture::EventKind::LifeNum, .stream_code = kFullOrderLogStreamCode, .value = 8});
            else if (profile == "fol-clear")
                queued_events.push_back({.kind = fixture::EventKind::ClearDeleted,
                                         .stream_code = kFullOrderLogStreamCode,
                                         .table_code = TableCode::kFortsUserorderbookReplOrders,
                                         .revision = std::numeric_limits<std::int64_t>::max()});
            else
                queued_events.push_back(
                    {.kind = fixture::EventKind::Begin, .stream_code = StreamCode::kFortsTradeRepl});
            profile.clear();
        }
        if (profile == "fol-pause" || profile == "fol-resume" || profile == "fol-wrong-session" ||
            profile == "fol-current-session") {
            std::filesystem::remove(fol_runner_control);
            if (profile == "fol-resume") {
                clear_option(Option::ListenerOpenNoService);
                profile.clear();
            } else {
                fol_runner_wrong_session = profile == "fol-wrong-session";
                if (profile == "fol-pause")
                    scenario.options[static_cast<std::size_t>(Option::ListenerOpenNoService)] = "p2ordbook://";
                for (auto* listener : connection->listeners)
                    if (listener && listener->stream_code == kFullOrderLogStreamCode &&
                        listener->state == kStateActive) {
                        listener->state = kStateError;
                        std::uint32_t reason = profile == "fol-pause" ? 0xA006 : 0;
                        return emit_simple_message(*listener, kCgMsgClose, &reason, sizeof reason);
                    }
                return kCgErrOk;
            }
        }
        if (!profile.empty() && profile != fol_runner_profile) {
            if (profile != "fresh" && profile != "stale" && profile != "quiet" && profile != "dead" &&
                profile != "invalid")
                return kCgErrInvalidArgument;
            fol_runner_profile = profile;
            if (profile == "dead")
                return kCgErrOk; // Leave its published snapshot/ONLINE identity intact; emit no more FOL events.
            for (auto* listener : connection->listeners)
                if (listener && listener->stream_code == kFullOrderLogStreamCode) {
                    // A real generation change is required: snapshot-table rows are not online deltas.
                    listener->state = kStateError;
                    return emit_simple_message(*listener, kCgMsgClose);
                }
        }
    }
    if (fake_flag(Option::ConnHoldOpening) || fake_flag(Option::ConnToOpening)) {
        connection->state = kStateOpening;
        return kCgErrTimeout;
    }
    if (connection->state == kStateOpening) {
        connection->state = kStateActive;
        return kCgErrTimeout;
    }
    if (fake_flag(Option::ProcessInvalidArgument))
        return kCgErrInvalidArgument;
    if (fake_flag(Option::ProcessInternalActive))
        return kCgErrInternal;
    if (fake_flag(Option::ConnectionInternalLoss)) {
        connection->state = kStateError;
        return kCgErrInternal;
    }
    if (fake_flag(Option::ConnectionClosed)) {
        connection->state = kStateClosed;
        return kCgErrIncorrectState;
    }
    if (fake_flag(Option::DecodeCorruption)) {
        for (auto* listener : connection->listeners) {
            if (listener->stream_code == StreamCode::kFortsAggrRepl && listener->state == kStateActive &&
                !listener->message_plans.empty()) {
                const auto& plan = listener->message_plans.front();
                std::byte byte{};
                CgMsgStreamData row{.type = kCgMsgStreamData,
                                    .data_size = 1,
                                    .data = &byte,
                                    .msg_index = plan.msg_index,
                                    .msg_name = plan.message_name.c_str()};
                const auto error = listener->callback(connection, listener, &row, listener->callback_data);
                listener->state = kStateError;
                if (fake_flag(Option::CallbackProcessInternal)) {
                    connection->state = kStateError;
                    return kCgErrInternal;
                }
                return error;
            }
        }
    }
    if (fake_flag(Option::CallbackCorruption)) {
        for (auto* listener : connection->listeners) {
            if (!listener->reply_listener && listener->stream_code == StreamCode::kFortsPosRepl &&
                listener->state == kStateActive) {
                const auto error = emit_simple_message(*listener, kCgMsgTnCommit);
                listener->state = kStateError;
                if (fake_flag(Option::CallbackProcessInternal)) {
                    connection->state = kStateError;
                    return kCgErrInternal;
                }
                return error;
            }
        }
    }
    if (fake_flag(Option::ConnectionError)) {
        connection->state = kStateError;
        return kCgErrIncorrectState;
    }

    if (connection->state != kStateActive) {
        return kCgErrIncorrectState;
    }

    if (fake_flag(Option::TradeOpenErrorPosDrift) && !connection->pos_anchor_drift_emitted) {
        FakeListener* pos_listener = nullptr;
        bool trade_open_failed = connection->trade_open_error_seen;
        for (auto* listener : connection->listeners) {
            if (listener == nullptr || listener->reply_listener) {
                continue;
            }
            if (listener->stream_code == StreamCode::kFortsPosRepl && listener->state == kStateActive) {
                pos_listener = listener;
            } else if (listener->stream_code == StreamCode::kFortsTradeRepl && listener->state == kStateError) {
                trade_open_failed = true;
            }
        }
        if (pos_listener != nullptr && trade_open_failed) {
            const auto script = script_for_stream(StreamCode::kFortsPosRepl);
            const auto info = std::ranges::find_if(
                script, [](const auto& message) { return message.table_code == TableCode::kFortsPosReplInfo; });
            if (info == script.end()) {
                return kCgErrIncorrectState;
            }
            auto drifted = *info;
            if (auto* rev = find_field(drifted, FieldCode::kFortsPosReplInfoTradesRev)) {
                rev->signed_value = 45;
            }
            if (const auto result = emit_simple_message(*pos_listener, kCgMsgTnBegin); result != kCgErrOk) {
                return result;
            }
            if (const auto result = emit_stream_message(*pos_listener, drifted); result != kCgErrOk) {
                return result;
            }
            if (const auto result = emit_simple_message(*pos_listener, kCgMsgTnCommit); result != kCgErrOk) {
                return result;
            }
            connection->pos_anchor_drift_emitted = true;
            return kCgErrOk;
        }
    }

    if (connection->script_emitted && fake_flag(Option::FirstOrderBboShift) &&
        !connection->first_order_bbo_shift_emitted) {
        for (auto* listener : connection->listeners) {
            if (!listener || listener->reply_listener || listener->state != kStateActive ||
                listener->stream_code != StreamCode::kFortsAggrRepl)
                continue;
            if (auto error = emit_simple_message(*listener, kCgMsgTnBegin); error != kCgErrOk)
                return error;
            for (auto row : script_for_stream(listener->stream_code)) {
                if (row.table_code != TableCode::kFortsAggrReplOrdersAggr)
                    continue;
                const auto* dir = find_field(row, FieldCode::kFortsAggrReplOrdersAggrDir);
                find_field(row, FieldCode::kFortsAggrReplOrdersAggrPrice)->text =
                    dir->signed_value == 1 ? "110000" : "110250";
                row.rev += 1000;
                if (auto* rev = find_field(row, FieldCode::kFortsAggrReplOrdersAggrReplRev))
                    rev->signed_value = row.rev;
                if (auto error = emit_stream_message(*listener, row); error != kCgErrOk)
                    return error;
            }
            if (auto error = emit_simple_message(*listener, kCgMsgTnCommit); error != kCgErrOk)
                return error;
        }
        connection->first_order_bbo_shift_emitted = true;
        return kCgErrOk;
    }

    if (connection->script_emitted && fake_flag(Option::AggrUnrelatedUpdateAfterReady) &&
        !connection->unrelated_aggr_update_emitted) {
        for (auto* listener : connection->listeners) {
            if (listener == nullptr || listener->reply_listener || listener->state != kStateActive ||
                listener->stream_code != StreamCode::kFortsAggrRepl)
                continue;
            const auto script = script_for_stream(listener->stream_code);
            const auto unrelated = std::ranges::find_if(
                script, [](const auto& message) { return message.table_code == TableCode::kFortsAggrReplOrdersAggr; });
            if (unrelated == script.end())
                return kCgErrIncorrectState;
            auto row = *unrelated;
            if (auto* isin = find_field(row, FieldCode::kFortsAggrReplOrdersAggrIsinId))
                isin->signed_value = 2002;
            if (auto* repl = find_field(row, FieldCode::kFortsAggrReplOrdersAggrReplId))
                repl->signed_value = 9202;
            if (auto* rev = find_field(row, FieldCode::kFortsAggrReplOrdersAggrReplRev))
                rev->signed_value = 92;
            if (auto* moment = find_field(row, FieldCode::kFortsAggrReplOrdersAggrMoment))
                moment->signed_value = 1700000092;
            if (const auto result = emit_simple_message(*listener, kCgMsgTnBegin); result != kCgErrOk)
                return result;
            if (const auto result = emit_stream_message(*listener, row); result != kCgErrOk)
                return result;
            if (const auto result = emit_simple_message(*listener, kCgMsgTnCommit); result != kCgErrOk)
                return result;
        }
        connection->unrelated_aggr_update_emitted = true;
        return kCgErrOk;
    }

    if (connection->script_emitted && fake_flag(Option::SessionPriceRevision) &&
        !connection->session_price_revision_emitted) {
        for (auto* listener : connection->listeners) {
            if (!listener || listener->reply_listener || listener->state != kStateActive ||
                listener->stream_code != StreamCode::kFortsRefdataRepl)
                continue;
            const auto script = script_for_stream(listener->stream_code);
            for (auto row : script) {
                if (row.table_code != TableCode::kFortsRefdataReplFutSessContents)
                    continue;
                row.rev = 4;
                if (auto* rev = find_field(row, FieldCode::kFortsRefdataReplFutSessContentsReplRev))
                    rev->signed_value = 4;
                if (auto error = emit_simple_message(*listener, kCgMsgTnBegin); error != kCgErrOk)
                    return error;
                if (auto error = emit_stream_message(*listener, row); error != kCgErrOk)
                    return error;
                if (auto error = emit_simple_message(*listener, kCgMsgTnCommit); error != kCgErrOk)
                    return error;
            }
        }
        connection->session_price_revision_emitted = true;
        return kCgErrOk;
    }

    if (fake_flag(Option::ForceTradeTerminal) && !connection->forced_trade_terminal_emitted) {
        g_cancel_after_cleanup = true;
        for (auto* listener : connection->listeners) {
            if (listener == nullptr || listener->reply_listener || listener->state != kStateActive)
                continue;
            if (listener->stream_code == StreamCode::kFortsTradeRepl ||
                listener->stream_code == StreamCode::kFortsUserorderbookRepl)
                listener->script_emitted = false;
        }
        connection->forced_trade_terminal_emitted = true;
        connection->script_emitted = false;
    }

    if (connection->script_emitted && connection->pending_replies.empty() &&
        fake_flag(Option::UserorderbookPeriodicRefresh)) {
        FakeListener* userbook = nullptr;
        for (auto* listener : connection->listeners) {
            if (listener != nullptr && !listener->reply_listener && listener->state == kStateActive &&
                listener->stream_code == StreamCode::kFortsUserorderbookRepl) {
                userbook = listener;
                break;
            }
        }
        if (userbook == nullptr) {
            return kCgErrIncorrectState;
        }
        if (!connection->userbook_periodic_clear_emitted) {
            for (const auto table_code :
                 {TableCode::kFortsUserorderbookReplOrders, TableCode::kFortsUserorderbookReplMultilegOrders}) {
                const auto* plan = find_message_plan(*userbook, table_code);
                if (plan == nullptr) {
                    return kCgErrIncorrectState;
                }
                auto clear_deleted = make_clear_deleted_payload(static_cast<std::uint32_t>(plan->msg_index), 9, 0);
                if (const auto result = emit_simple_message(*userbook, kCgMsgP2replClearDeleted, clear_deleted.data(),
                                                            clear_deleted.size());
                    result != kCgErrOk) {
                    return result;
                }
            }
            connection->userbook_periodic_clear_emitted = true;
            return kCgErrOk;
        }
        if (!connection->userbook_periodic_info_emitted) {
            const auto script = script_for_stream(StreamCode::kFortsUserorderbookRepl);
            const auto info = std::ranges::find_if(script, [](const auto& message) {
                return message.table_code == TableCode::kFortsUserorderbookReplInfo;
            });
            if (info == script.end()) {
                return kCgErrIncorrectState;
            }
            if (const auto result = emit_simple_message(*userbook, kCgMsgTnBegin); result != kCgErrOk) {
                return result;
            }
            if (const auto result = emit_stream_message(*userbook, *info); result != kCgErrOk) {
                return result;
            }
            if (const auto result = emit_simple_message(*userbook, kCgMsgTnCommit); result != kCgErrOk) {
                return result;
            }
            connection->userbook_periodic_info_emitted = true;
            connection->liveness_event_emitted = true;
            return kCgErrOk;
        }
    }

    const bool pending_status_snapshot =
        std::any_of(connection->listeners.begin(), connection->listeners.end(), [](const auto* listener) {
            return listener && !listener->script_emitted &&
                   (listener->stream_code == StreamCode::kFortsSessionstateRepl ||
                    listener->stream_code == StreamCode::kFortsInstrumentstateRepl);
        });
    if (connection->script_emitted && connection->pending_replies.empty() && !connection->liveness_event_emitted &&
        !pending_status_snapshot) {
        if (fake_flag(Option::RemoveTargetAfterReady)) {
            for (auto* listener : connection->listeners) {
                if (listener == nullptr || listener->reply_listener || listener->state != kStateActive ||
                    listener->stream_code != StreamCode::kFortsRefdataRepl) {
                    continue;
                }
                const auto* plan = find_message_plan(*listener, TableCode::kFortsRefdataReplFutSessContents);
                if (plan == nullptr) {
                    return kCgErrIncorrectState;
                }
                auto clear_deleted = make_clear_deleted_payload(static_cast<std::uint32_t>(plan->msg_index),
                                                                std::numeric_limits<std::int64_t>::max(), 0);
                if (const auto result = emit_simple_message(*listener, kCgMsgP2replClearDeleted, clear_deleted.data(),
                                                            clear_deleted.size());
                    result != kCgErrOk) {
                    return result;
                }
                if (const auto result = emit_simple_message(*listener, kCgMsgTnBegin); result != kCgErrOk) {
                    return result;
                }
                if (const auto result = emit_simple_message(*listener, kCgMsgTnCommit); result != kCgErrOk) {
                    return result;
                }
            }
            connection->liveness_event_emitted = true;
            return kCgErrOk;
        }
        const char* targeted_private_error = option(Option::PrivateErrorStreamAfterReady);
        const bool targeted_private_error_configured =
            targeted_private_error != nullptr && *targeted_private_error != '\0';
        const bool private_liveness = targeted_private_error_configured || fake_flag(Option::PrivateCloseAfterReady) ||
                                      fake_flag(Option::PrivateLifenumAfterReady) ||
                                      fake_flag(Option::PrivateErrorAfterReady);
        const bool aggr_liveness = fake_flag(Option::AggrCloseAfterReady) || fake_flag(Option::AggrLifenumAfterReady) ||
                                   fake_flag(Option::AggrClearAfterReady) || fake_flag(Option::AggrErrorAfterReady);
        if (private_liveness || aggr_liveness) {
            for (auto* listener : connection->listeners) {
                if (listener == nullptr || listener->reply_listener || listener->state != kStateActive) {
                    continue;
                }
                const bool is_aggr = listener->stream_code == StreamCode::kFortsAggrRepl;
                if ((is_aggr && !aggr_liveness) || (!is_aggr && !private_liveness)) {
                    continue;
                }
                const bool targeted_error = !is_aggr && targeted_private_error_configured &&
                                            listener->settings.find(targeted_private_error) != std::string::npos;
                if (!is_aggr && targeted_private_error_configured && !targeted_error)
                    continue;
                if ((is_aggr && fake_flag(Option::AggrErrorAfterReady)) || targeted_error ||
                    (!is_aggr && fake_flag(Option::PrivateErrorAfterReady))) {
                    if (!is_aggr && fake_flag(Option::SinglePrivateError) &&
                        listener->stream_code != StreamCode::kFortsPosRepl)
                        continue;
                    listener->state = kStateError;
                    continue;
                }
                if (is_aggr && fake_flag(Option::AggrClearAfterReady)) {
                    auto clear = make_clear_deleted_payload(0, 1, 0);
                    if (const auto result =
                            emit_simple_message(*listener, kCgMsgP2replClearDeleted, clear.data(), clear.size());
                        result != kCgErrOk)
                        return result;
                    continue;
                }
                if ((is_aggr && fake_flag(Option::AggrCloseAfterReady)) ||
                    (!is_aggr && fake_flag(Option::PrivateCloseAfterReady))) {
                    listener->state = kStateClosed;
                    if (const auto result = emit_simple_message(*listener, kCgMsgClose); result != kCgErrOk) {
                        return result;
                    }
                } else {
                    CgDataLifeNum life_num{.life_number = 8, .flags = 0};
                    if (const auto result =
                            emit_simple_message(*listener, kCgMsgP2replLifenum, &life_num, sizeof(life_num));
                        result != kCgErrOk) {
                        return result;
                    }
                }
            }
            connection->liveness_event_emitted = true;
            return kCgErrOk;
        }
    }
    if (connection->script_emitted && fake_flag(Option::RefdataOnlyNewGeneration)) {
        for (auto* listener : connection->listeners) {
            if (listener && listener->stream_code == StreamCode::kFortsRefdataRepl && listener->state == kStateActive) {
                const auto result = emit_script(*listener);
                clear_option(Option::RefdataOnlyNewGeneration);
                return result;
            }
        }
    }
    if (connection->script_emitted &&
        ((fake_flag(Option::PrepublishNextSession) && !connection->next_session_prepublished) ||
         (fake_flag(Option::LiveSessionSwitch) && !connection->live_session_switched))) {
        const bool switching = fake_flag(Option::LiveSessionSwitch);
        const auto emit_transaction = [&](FakeListener& listener, std::vector<FakeMessageScript> rows) {
            if (const auto result = emit_simple_message(listener, kCgMsgTnBegin); result != kCgErrOk)
                return result;
            for (auto& row : rows) {
                row.rev += 100;
                for (auto& field : row.fields) {
                    const auto* descriptor = FindFieldByCode(field.field_code);
                    if (descriptor && descriptor->field_name == "replRev")
                        field.signed_value = row.rev;
                    if (descriptor && descriptor->field_name == "replID")
                        field.signed_value += 100;
                }
                if (const auto result = emit_stream_message(listener, row); result != kCgErrOk)
                    return result;
            }
            return emit_simple_message(listener, kCgMsgTnCommit);
        };
        for (auto* listener : connection->listeners) {
            if (!listener || listener->reply_listener || listener->state != kStateActive)
                continue;
            auto rows = script_for_stream(listener->stream_code);
            if (!switching && listener->stream_code == StreamCode::kFortsRefdataRepl) {
                std::erase_if(rows, [](const auto& row) {
                    return row.table_code != TableCode::kFortsRefdataReplSession &&
                           row.table_code != TableCode::kFortsRefdataReplFutSessContents;
                });
                for (auto& row : rows)
                    for (auto code :
                         {FieldCode::kFortsRefdataReplSessionSessId, FieldCode::kFortsRefdataReplFutSessContentsSessId})
                        if (auto* day = find_field(row, code))
                            ++day->signed_value;
            } else if (switching && listener->stream_code == StreamCode::kFortsSessionstateRepl) {
                auto next = rows;
                for (auto& row : rows)
                    if (auto* status = find_field(row, FieldCode::kFortsSessionstateReplSessionStatePublicState))
                        status->signed_value = 3;
                for (auto& row : next) {
                    ++find_field(row, FieldCode::kFortsSessionstateReplSessionStateSessId)->signed_value;
                    find_field(row, FieldCode::kFortsSessionstateReplSessionStatePublicState)->signed_value = 1;
                    ++row.rev;
                }
                rows.insert(rows.end(), next.begin(), next.end());
            } else if (switching && listener->stream_code == StreamCode::kFortsInstrumentstateRepl) {
                // Establish the new stream session before independently publishing
                // its instrument statuses; old-epoch rows must not be relabelled.
                std::stable_sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
                    return a.table_code == TableCode::kFortsInstrumentstateReplSysEvents &&
                           b.table_code != TableCode::kFortsInstrumentstateReplSysEvents;
                });
                for (auto& row : rows) {
                    if (auto* session = find_field(row, FieldCode::kFortsInstrumentstateReplSysEventsSessId))
                        ++session->signed_value;
                    if (auto* event = find_field(row, FieldCode::kFortsInstrumentstateReplSysEventsEventId))
                        event->signed_value += 100;
                }
            } else if (switching && listener->stream_code == StreamCode::kFortsAggrRepl) {
                std::erase_if(rows,
                              [](const auto& row) { return row.table_code != TableCode::kFortsAggrReplSysEvents; });
                for (auto& row : rows) {
                    ++find_field(row, FieldCode::kFortsAggrReplSysEventsSessId)->signed_value;
                    find_field(row, FieldCode::kFortsAggrReplSysEventsEventType)->signed_value = 1;
                    find_field(row, FieldCode::kFortsAggrReplSysEventsEventId)->signed_value += 100;
                }
            } else
                continue;
            if (const auto result = emit_transaction(*listener, std::move(rows)); result != kCgErrOk)
                return result;
        }
        if (switching)
            connection->live_session_switched = true;
        else
            connection->next_session_prepublished = true;
        return kCgErrOk;
    }
    if (full_order_log_replay.remaining)
        return full_order_log_replay.emit(*connection);
    if (!queued_events.empty()) {
        const auto& event = queued_events.front();
        if (event.kind == fixture::EventKind::ConnectionError) {
            queued_events.pop_front();
            connection->state = kStateError;
            return kCgErrIncorrectState;
        }
        const bool reply = event.kind == fixture::EventKind::Reply;
        auto target = std::ranges::find_if(connection->listeners, [&](const auto* listener) {
            return listener && listener->state == kStateActive &&
                   (reply ? listener->reply_listener
                          : !listener->reply_listener && listener->stream_code == event.stream_code);
        });
        if (target != connection->listeners.end()) {
            auto owned = std::move(queued_events.front());
            queued_events.pop_front();
            auto& listener = **target;
            switch (owned.kind) {
            case fixture::EventKind::Row:
                return emit_stream_message(
                    listener,
                    {.table_code = owned.table_code, .rev = owned.revision, .fields = std::move(owned.fields)});
            case fixture::EventKind::Reply:
                return emit_reply_message(listener, {.message_id = static_cast<std::uint32_t>(owned.message_id),
                                                     .user_id = owned.user_id,
                                                     .payload = std::move(owned.payload),
                                                     .timed_out = owned.timed_out});
            case fixture::EventKind::Begin:
                return emit_simple_message(listener, kCgMsgTnBegin);
            case fixture::EventKind::Commit: {
                const auto result = emit_simple_message(listener, kCgMsgTnCommit);
                if (result || !owned.value || !raw_ordlog(listener.settings))
                    return result;
                // Model a transport close in the same owner poll as the final commit.
                listener.state = kStateClosed;
                auto reason = static_cast<std::uint32_t>(owned.value);
                return emit_simple_message(listener, kCgMsgClose, &reason, sizeof(reason));
            }
            case fixture::EventKind::Online:
                return emit_simple_message(listener, kCgMsgP2replOnline);
            case fixture::EventKind::Close: {
                listener.state = kStateClosed;
                auto reason = static_cast<std::uint32_t>(owned.value);
                return emit_simple_message(listener, kCgMsgClose, &reason, sizeof(reason));
            }
            case fixture::EventKind::LifeNum: {
                CgDataLifeNum data{.life_number = static_cast<std::uint32_t>(owned.value), .flags = owned.flags};
                return emit_simple_message(listener, kCgMsgP2replLifenum, &data, sizeof(data));
            }
            case fixture::EventKind::ClearDeleted: {
                const auto* plan = find_message_plan(listener, owned.table_code);
                if (!plan)
                    return listener.tables_filtered ? kCgErrOk : kCgErrInvalidArgument;
                auto data = make_clear_deleted_payload(static_cast<std::uint32_t>(plan->msg_index), owned.revision,
                                                       owned.flags);
                return emit_simple_message(listener, kCgMsgP2replClearDeleted, data.data(), data.size());
            }
            case fixture::EventKind::ListenerError:
                listener.state = kStateError;
                return kCgErrOk;
            case fixture::EventKind::ConnectionError:
                break;
            }
        }
    }
    const bool pending_new_listener =
        std::any_of(connection->listeners.begin(), connection->listeners.end(), [](const auto* listener) {
            return listener != nullptr && !listener->reply_listener && listener->state == kStateActive &&
                   !listener->script_emitted;
        });
    if (connection->script_emitted && !pending_new_listener && scenario.continuous_input &&
        connection->pending_replies.empty()) {
        for (auto* listener : connection->listeners)
            if (listener && listener->state == kStateActive && listener->stream_code == StreamCode::kFortsAggrRepl) {
                const auto rows = script_for_stream(listener->stream_code);
                auto found = std::ranges::find_if(
                    rows, [](const auto& row) { return row.table_code == TableCode::kFortsAggrReplOrdersAggr; });
                if (found != rows.end()) {
                    auto row = *found;
                    row.rev += static_cast<std::int64_t>(process_calls);
                    find_field(row, FieldCode::kFortsAggrReplOrdersAggrReplRev)->signed_value = row.rev;
                    if (auto result = emit_simple_message(*listener, kCgMsgTnBegin); result != kCgErrOk)
                        return result;
                    if (auto result = emit_stream_message(*listener, row); result != kCgErrOk)
                        return result;
                    return emit_simple_message(*listener, kCgMsgTnCommit);
                }
            }
        return kCgErrOk;
    }
    if (connection->script_emitted && connection->pending_replies.empty()) {
        if (!pending_new_listener) {
            if ((fol_runner_profile == "quiet" || fol_runner_profile == "dead") &&
                std::chrono::steady_clock::now() >= fol_runner_next_activity) {
                fol_runner_next_activity = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
                const auto code = fol_runner_profile == "quiet" ? kFullOrderLogStreamCode : StreamCode::kFortsTradeRepl;
                for (auto* listener : connection->listeners)
                    if (listener && listener->state == kStateActive && listener->stream_code == code) {
                        if (const auto error = emit_simple_message(*listener, kCgMsgTnBegin); error != kCgErrOk)
                            return error;
                        if (code == kFullOrderLogStreamCode)
                            if (const auto error =
                                    emit_stream_message(*listener, {.table_code = TableCode::kFortsTradeReplSysEvents});
                                error != kCgErrOk)
                                return error;
                        return emit_simple_message(*listener, kCgMsgTnCommit);
                    }
            }
            if (scenario.simulate_idle_wait && timeout_ms)
                std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
            return kCgErrTimeout;
        }
    }

    bool emitted_any = false;
    const auto emit_listener = [&](FakeListener* listener) -> std::uint32_t {
        if (listener == nullptr || listener->state != kStateActive ||
            (!listener->reply_listener && listener->script_emitted) || listener->callback == nullptr ||
            listener->callback_data == nullptr) {
            return kCgErrOk;
        }
        if (listener->reply_listener) {
            for (const auto& reply : connection->pending_replies) {
                if (const auto result = emit_reply_message(*listener, reply); result != kCgErrOk) {
                    return result;
                }
                emitted_any = true;
            }
            return kCgErrOk;
        }
        if (fake_flag(Option::DelayUserorderbook) && listener->stream_code == StreamCode::kFortsUserorderbookRepl)
            return kCgErrOk;
        if (fake_flag(Option::StatusRefreshStall) && listener->open_attempt_count >= 2 &&
            (listener->stream_code == StreamCode::kFortsSessionstateRepl ||
             listener->stream_code == StreamCode::kFortsInstrumentstateRepl))
            return kCgErrOk;
        const auto result = emit_script(*listener);
        if (result != kCgErrOk) {
            return result;
        }
        listener->script_emitted = true;
        emitted_any = true;
        return kCgErrOk;
    };
    if (fake_flag(Option::StatusBeforeRefdata)) {
        for (auto* listener : connection->listeners) {
            if (listener && (listener->stream_code == StreamCode::kFortsSessionstateRepl ||
                             listener->stream_code == StreamCode::kFortsInstrumentstateRepl)) {
                if (const auto result = emit_listener(listener); result != kCgErrOk)
                    return result;
            }
        }
    }
    const auto reply_first = fake_flag(Option::ReplyBeforeReplication);
    for (const auto pass_reply : {reply_first, !reply_first}) {
        for (auto* listener : connection->listeners) {
            if (listener != nullptr && listener->reply_listener == pass_reply) {
                if (const auto result = emit_listener(listener); result != kCgErrOk) {
                    return result;
                }
            }
        }
    }

    if (fake_flag(Option::PosAnchorDrift) && !connection->pos_anchor_drift_emitted) {
        FakeListener* pos_listener = nullptr;
        bool trade_replay_emitted = false;
        for (auto* listener : connection->listeners) {
            if (listener == nullptr || listener->reply_listener || listener->state != kStateActive) {
                continue;
            }
            if (listener->stream_code == StreamCode::kFortsPosRepl) {
                pos_listener = listener;
            } else if (listener->stream_code == StreamCode::kFortsTradeRepl && listener->script_emitted) {
                trade_replay_emitted = true;
            }
        }
        if (pos_listener != nullptr && trade_replay_emitted) {
            const auto script = script_for_stream(StreamCode::kFortsPosRepl);
            const auto info = std::ranges::find_if(
                script, [](const auto& message) { return message.table_code == TableCode::kFortsPosReplInfo; });
            if (info == script.end()) {
                return kCgErrIncorrectState;
            }
            auto drifted = *info;
            const auto* drift_kind = option(Option::PosAnchorDrift);
            if (drift_kind != nullptr && std::string_view(drift_kind) == "lifenum") {
                if (auto* lifenum = find_field(drifted, FieldCode::kFortsPosReplInfoTradesLifenum)) {
                    lifenum->signed_value = 8;
                }
            } else if (auto* rev = find_field(drifted, FieldCode::kFortsPosReplInfoTradesRev)) {
                rev->signed_value = 45;
            }
            if (const auto result = emit_simple_message(*pos_listener, kCgMsgTnBegin); result != kCgErrOk) {
                return result;
            }
            if (const auto result = emit_stream_message(*pos_listener, drifted); result != kCgErrOk) {
                return result;
            }
            if (const auto result = emit_simple_message(*pos_listener, kCgMsgTnCommit); result != kCgErrOk) {
                return result;
            }
            connection->pos_anchor_drift_emitted = true;
            emitted_any = true;
        }
    }

    if (!emitted_any) {
        if (scenario.simulate_idle_wait && timeout_ms)
            std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
        return kCgErrTimeout;
    }

    if (fol_matrix_bulk == MatrixBulk::ReplyPending) {
        // The owner drains several CGate calls per poll. Yield after 186 so
        // private cancellation rows commit after its reply watermark.
        fol_matrix_bulk = MatrixBulk::Yield;
        for (auto* listener : connection->listeners)
            if (listener && (listener->stream_code == StreamCode::kFortsTradeRepl ||
                             listener->stream_code == StreamCode::kFortsUserorderbookRepl))
                listener->script_emitted = false;
    }
    connection->pending_replies.clear();
    connection->script_emitted = true;
    return kCgErrOk;
}

std::uint32_t cg_conn_getstate(void* conn, std::uint32_t* state) {
    if (fake_flag(Option::ConnGetstateInternalOnce)) {
        clear_option(Option::ConnGetstateInternalOnce);
        return kCgErrInternal;
    }
    if (fake_flag(Option::ConnGetstateInternal))
        return kCgErrInternal;
    if (conn == nullptr || state == nullptr) {
        return kCgErrInvalidArgument;
    }
    auto* connection = static_cast<FakeConnection*>(conn);
    if (fake_flag(Option::ConnDirectClosed))
        connection->state = kStateClosed;
    *state = connection->state;
    return kCgErrOk;
}

std::uint32_t cg_lsn_new(void* conn, const char* settings, CgListenerCallback callback, void* data, void** lsnptr) {
    if (scenario.listener_create_result)
        return scenario.listener_create_result;
    if (!g_env_open || conn == nullptr || settings == nullptr || callback == nullptr || lsnptr == nullptr) {
        return !g_env_open ? kCgErrIncorrectState : kCgErrInvalidArgument;
    }
    if (relative_scheme_path_forbidden(settings)) {
        return kCgErrInvalidArgument;
    }
    if (std::string_view(settings).find(std::string_view{"p2mqreply://"}) != std::string_view::npos &&
        fake_flag(Option::DisableReplyListener)) {
        return kCgErrInvalidArgument;
    }

    auto* connection = static_cast<FakeConnection*>(conn);
    auto* listener = new FakeListener{};
    listener->settings = settings;
    listener->connection = connection;
    listener->callback = callback;
    listener->callback_data = data;
    listener->reply_listener = listener->settings.find("p2mqreply://") != std::string::npos;
    if (listener->reply_listener) {
        listener->stream_code = static_cast<StreamCode>(0);
        connection->listeners.push_back(listener);
        *lsnptr = listener;
        return kCgErrOk;
    }
    if (fake_flag(Option::FolRiskStreams) && configure_fol_risk_stream(*listener)) {
        connection->listeners.push_back(listener);
        ++listener_handles[listener->stream_code];
        last_listener_settings[listener->stream_code] = listener->settings;
        *lsnptr = listener;
        return kCgErrOk;
    }
    listener->stream_code = stream_code_from_settings(listener->settings);
    if (listener->stream_code != kFullOrderLogStreamCode && FindStreamByCode(listener->stream_code) == nullptr) {
        delete listener;
        return kCgErrInvalidArgument;
    }

    const auto script = script_for_stream(listener->stream_code);
    listener->scheme = build_scheme_for_messages(
        script, &listener->message_plans,
        listener->stream_code == kFullOrderLogStreamCode ||
            (listener->stream_code == StreamCode::kFortsRefdataRepl && fake_flag(Option::FullOrderLogRefdata)));
    if (!listener->scheme) {
        delete listener;
        return kCgErrIncorrectState;
    }
    if (!filter_listener_tables(*listener)) {
        delete listener;
        return kCgErrInvalidArgument;
    }
    // A public FILE OrdBook alias is not the private USERORDERBOOK schema.
    if (listener->stream_code == StreamCode::kFortsUserorderbookRepl &&
        listener->settings.find(";scheme=|FILE|") != std::string::npos && listener->settings.ends_with("|OrdBook"))
        for (auto& message : listener->scheme->messages)
            if (message->name == "orders")
                for (auto& field : message->fields)
                    if (field->name == "client_code") {
                        field->name = "anonymous_client_code";
                        field->desc.name = field->name.data();
                    }
    if (fake_flag(Option::WrongSchemeOverride) && listener->settings.find("WRONG_SCHEME") != std::string::npos) {
        listener->scheme = std::make_unique<OwnedScheme>();
        listener->message_plans.clear();
    }

    connection->listeners.push_back(listener);
    ++listener_handles[listener->stream_code];
    last_listener_settings[listener->stream_code] = listener->settings;
    *lsnptr = listener;
    return kCgErrOk;
}

std::uint32_t cg_lsn_destroy(void* listener) {
    if (listener == nullptr) {
        return kCgErrInvalidArgument;
    }
    auto* typed = static_cast<FakeListener*>(listener);
    if (typed->stream_code == StreamCode::kFortsDealsRepl && fake_flag(Option::DealsDestroyOnce)) {
        clear_option(Option::DealsDestroyOnce);
        return kCgErrInternal;
    }
    --listener_handles[typed->stream_code];
    detach_listener(typed->connection, typed);
    delete typed;
    return kCgErrOk;
}

struct FakeLayoutField {
    const char* name;
    const char* type;
    std::size_t offset;
    std::size_t size;
};

static void add_fake_message_layout(OwnedScheme& scheme, std::string_view name, std::uint32_t id, std::size_t size,
                                    std::initializer_list<FakeLayoutField> fields) {
    auto message = std::make_unique<OwnedMessage>();
    message->name = name;
    message->desc.name = message->name.data();
    message->desc.id = id;
    message->desc.size = size;
    message->desc.align = 4;
    for (const auto& field : fields) {
        auto owned = std::make_unique<OwnedField>();
        owned->name = field.name;
        owned->type_token = field.type;
        owned->desc.name = owned->name.data();
        owned->desc.type = owned->type_token.data();
        owned->desc.offset = field.offset;
        owned->desc.size = field.size;
        if (!message->fields.empty())
            message->fields.back()->desc.next = &owned->desc;
        message->fields.push_back(std::move(owned));
    }
    message->desc.fields = &message->fields.front()->desc;
    message->desc.num_fields = message->fields.size();
    if (!scheme.messages.empty())
        scheme.messages.back()->desc.next = &message->desc;
    scheme.messages.push_back(std::move(message));
    scheme.desc.messages = &scheme.messages.front()->desc;
    scheme.desc.num_messages = scheme.messages.size();
    scheme.desc.scheme_type = 1;
}

static std::unique_ptr<OwnedScheme> fake_trading_scheme(bool reply) {
    auto scheme = std::make_unique<OwnedScheme>();
#define FAKE_FIELD(message, field, token)                                                                              \
    FakeLayoutField {                                                                                                  \
        #field, token, offsetof(official_cgate99::message, field), sizeof(official_cgate99::message::field)            \
    }
#define FAKE_LAYOUT(message, ...)                                                                                      \
    add_fake_message_layout(*scheme, #message, official_cgate99::message##_msgid, sizeof(official_cgate99::message),   \
                            {__VA_ARGS__})
    if (reply) {
        FAKE_LAYOUT(FORTS_MSG176, FAKE_FIELD(FORTS_MSG176, code, "i4"), FAKE_FIELD(FORTS_MSG176, message, "c255"),
                    FAKE_FIELD(FORTS_MSG176, order_id1, "i8"), FAKE_FIELD(FORTS_MSG176, order_id2, "i8"));
        FAKE_LAYOUT(FORTS_MSG177, FAKE_FIELD(FORTS_MSG177, code, "i4"), FAKE_FIELD(FORTS_MSG177, message, "c255"),
                    FAKE_FIELD(FORTS_MSG177, amount, "i4"));
        FAKE_LAYOUT(FORTS_MSG179, FAKE_FIELD(FORTS_MSG179, code, "i4"), FAKE_FIELD(FORTS_MSG179, message, "c255"),
                    FAKE_FIELD(FORTS_MSG179, order_id, "i8"));
        FAKE_LAYOUT(FORTS_MSG186, FAKE_FIELD(FORTS_MSG186, code, "i4"), FAKE_FIELD(FORTS_MSG186, message, "c255"),
                    FAKE_FIELD(FORTS_MSG186, num_orders, "i4"));
        FAKE_LAYOUT(FORTS_MSG99, FAKE_FIELD(FORTS_MSG99, queue_size, "i4"),
                    FAKE_FIELD(FORTS_MSG99, penalty_remain, "i4"), FAKE_FIELD(FORTS_MSG99, message, "c128"));
        FAKE_LAYOUT(FORTS_MSG100, FAKE_FIELD(FORTS_MSG100, code, "i4"), FAKE_FIELD(FORTS_MSG100, message, "c255"));
    } else {
        FAKE_LAYOUT(AddOrder, FAKE_FIELD(AddOrder, broker_code, "c4"), FAKE_FIELD(AddOrder, isin_id, "i4"),
                    FAKE_FIELD(AddOrder, client_code, "c3"), FAKE_FIELD(AddOrder, dir, "i4"),
                    FAKE_FIELD(AddOrder, type, "i4"), FAKE_FIELD(AddOrder, amount, "i4"),
                    FAKE_FIELD(AddOrder, price, "c17"), FAKE_FIELD(AddOrder, comment, "c20"),
                    FAKE_FIELD(AddOrder, broker_to, "c20"), FAKE_FIELD(AddOrder, ext_id, "i4"),
                    FAKE_FIELD(AddOrder, is_check_limit, "i4"), FAKE_FIELD(AddOrder, date_exp, "c8"),
                    FAKE_FIELD(AddOrder, dont_check_money, "i4"), FAKE_FIELD(AddOrder, match_ref, "c10"),
                    FAKE_FIELD(AddOrder, ncc_request, "i1"), FAKE_FIELD(AddOrder, compliance_id, "c1"));
        FAKE_LAYOUT(DelOrder, FAKE_FIELD(DelOrder, broker_code, "c4"), FAKE_FIELD(DelOrder, order_id, "i8"),
                    FAKE_FIELD(DelOrder, ncc_request, "i1"), FAKE_FIELD(DelOrder, client_code, "c3"),
                    FAKE_FIELD(DelOrder, isin_id, "i4"));
        FAKE_LAYOUT(MoveOrder, FAKE_FIELD(MoveOrder, broker_code, "c4"), FAKE_FIELD(MoveOrder, regime, "i4"),
                    FAKE_FIELD(MoveOrder, order_id1, "i8"), FAKE_FIELD(MoveOrder, amount1, "i4"),
                    FAKE_FIELD(MoveOrder, price1, "c17"), FAKE_FIELD(MoveOrder, ext_id1, "i4"),
                    FAKE_FIELD(MoveOrder, order_id2, "i8"), FAKE_FIELD(MoveOrder, amount2, "i4"),
                    FAKE_FIELD(MoveOrder, price2, "c17"), FAKE_FIELD(MoveOrder, ext_id2, "i4"),
                    FAKE_FIELD(MoveOrder, is_check_limit, "i4"), FAKE_FIELD(MoveOrder, ncc_request, "i1"),
                    FAKE_FIELD(MoveOrder, client_code, "c3"), FAKE_FIELD(MoveOrder, isin_id, "i4"),
                    FAKE_FIELD(MoveOrder, compliance_id, "c1"));
        FAKE_LAYOUT(DelUserOrders, FAKE_FIELD(DelUserOrders, broker_code, "c4"),
                    FAKE_FIELD(DelUserOrders, buy_sell, "i4"), FAKE_FIELD(DelUserOrders, non_system, "i4"),
                    FAKE_FIELD(DelUserOrders, code, "c3"), FAKE_FIELD(DelUserOrders, base_contract_code, "c25"),
                    FAKE_FIELD(DelUserOrders, ext_id, "i4"), FAKE_FIELD(DelUserOrders, isin_id, "i4"),
                    FAKE_FIELD(DelUserOrders, instrument_mask, "i1"));
    }
#undef FAKE_LAYOUT
#undef FAKE_FIELD
    return scheme;
}

std::uint32_t cg_lsn_open(void* listener, const char* settings) {
    auto* typed = static_cast<FakeListener*>(listener);
    if (const auto result = configured_result(Option::ListenerOpenResult); result != kCgErrOk)
        return result;
    if (listener == nullptr) {
        return kCgErrInvalidArgument;
    }
    typed->open_settings = settings ? settings : "";
    for (auto& plan : typed->message_plans)
        plan.revision_floor.reset();
    auto parameters = std::string_view(typed->open_settings);
    while (!parameters.empty()) {
        const auto end = parameters.find(';');
        const auto parameter = parameters.substr(0, end);
        if (parameter.starts_with("rev.")) {
            const auto equals = parameter.find('=');
            if (equals == std::string_view::npos)
                return kCgErrInvalidArgument;
            const auto table = parameter.substr(4, equals - 4);
            auto plan = std::ranges::find_if(typed->message_plans,
                                             [table](const auto& row) { return row.message_name == table; });
            if (plan == typed->message_plans.end() || plan->revision_floor)
                return kCgErrInvalidArgument;
            const auto value = parameter.substr(equals + 1);
            std::int64_t revision{};
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), revision);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || revision < 0 ||
                typed->open_settings.find("lifenum=") == std::string::npos ||
                typed->open_settings.find("replstate=") != std::string::npos)
                return kCgErrInvalidArgument;
            plan->revision_floor = revision;
        }
        if (end == std::string_view::npos)
            break;
        parameters.remove_prefix(end + 1);
    }
    last_listener_open_settings[typed->stream_code] = typed->open_settings;
    if (typed->stream_code == StreamCode::kFortsTradeRepl)
        last_trade_open_settings = typed->open_settings;
    if (typed->stream_code == StreamCode::kFortsSessionstateRepl ||
        typed->stream_code == StreamCode::kFortsInstrumentstateRepl)
        ++g_status_open_count;
    // Every listener reopen must re-emit its own fresh snapshot, independently.
    typed->script_emitted = false;
    ++typed->open_attempt_count;
    ++listener_opens[typed->stream_code];
    if (typed->open_attempt_count >= 2 &&
        (typed->stream_code == StreamCode::kFortsSessionstateRepl ||
         typed->stream_code == StreamCode::kFortsInstrumentstateRepl) &&
        fake_flag(Option::StatusRefreshOpenErrorOnce)) {
        clear_option(Option::StatusRefreshOpenErrorOnce);
        return kCgErrInternal;
    }
    if (const auto* no_service = option(Option::ListenerOpenNoService);
        no_service != nullptr && *no_service != '\0' &&
        (std::string_view(no_service) == "1" || typed->settings.find(no_service) != std::string::npos)) {
        typed->state = kStateError;
        return kCgErrServiceUnavailable;
    }
    const bool refdata_error_once =
        typed->stream_code == StreamCode::kFortsRefdataRepl && fake_flag(Option::RefdataOpenErrorOnce);
    const bool trade_error_once = typed->stream_code == StreamCode::kFortsTradeRepl &&
                                  (fake_flag(Option::TradeOpenErrorOnce) || fake_flag(Option::TradeOpenErrorPosDrift));
    const bool first_trade_error =
        trade_error_once && (typed->connection == nullptr || !typed->connection->trade_open_error_seen);
    if (typed->open_attempt_count == 1 && (refdata_error_once || first_trade_error)) {
        typed->state = kStateError;
        if (first_trade_error && typed->connection != nullptr) {
            typed->connection->trade_open_error_seen = true;
        }
        return kCgErrOk;
    }
    if (typed->stream_code == StreamCode::kFortsAggrRepl && typed->open_attempt_count >= 2) {
        if (const auto result = configured_result(Option::AggrReopenOpenResult); result != kCgErrOk) {
            return result;
        }
        if (fake_flag(Option::AggrReopenOpenNoService)) {
            return kCgErrServiceUnavailable;
        }
    }
    if (const auto* opening_once = option(Option::LsnOpeningStateOnce);
        opening_once != nullptr && *opening_once != '\0' && typed->open_attempt_count == 1 &&
        (std::string_view(opening_once) == "1" || typed->settings.find(opening_once) != std::string::npos)) {
        typed->state = kStateOpening;
        return kCgErrOk;
    }
    if (const auto* error_once = option(Option::LsnErrorStateOnce);
        error_once != nullptr && *error_once != '\0' && typed->open_attempt_count == 1 &&
        (std::string_view(error_once) == "1" || typed->settings.find(error_once) != std::string::npos)) {
        typed->state = kStateError;
        return kCgErrOk;
    }
    if (fake_flag(Option::LsnOpeningState)) {
        typed->state = kStateOpening;
        return kCgErrOk;
    }
    if (fake_flag(Option::LsnErrorState)) {
        typed->state = kStateError;
        return kCgErrOk;
    }
    typed->state = kStateActive;
    if (typed->reply_listener) {
        typed->scheme = fake_trading_scheme(true);
        if (fake_flag(Option::ReplyLayoutTypeMismatch)) {
            auto& field = *typed->scheme->messages.front()->fields.front();
            field.type_token = "u4";
            field.desc.type = field.type_token.data();
        }
    }
    if (typed->stream_code == StreamCode::kFortsDealsRepl && fake_flag(Option::DealsLifeNumBeforeOpen)) {
        CgDataLifeNum life{.life_number = scenario.deals_server_lifenum ? scenario.deals_server_lifenum
                                                                        : (fake_flag(Option::FreshPosAnchor) ? 8u : 7u),
                           .flags = 0};
        if (const auto result = emit_simple_message(*typed, kCgMsgP2replLifenum, &life, sizeof(life));
            result != kCgErrOk)
            return result;
    }
    if (is_t1_fol_environment(*typed) &&
        std::string_view(option(Option::FolRiskStreams)) != "t1-environment-zero-life") {
        CgDataLifeNum life{.life_number = kT1FolEnvironmentLifeNum};
        if (const auto result = emit_simple_message(*typed, kCgMsgP2replLifenum, &life, sizeof(life));
            result != kCgErrOk)
            return result;
    }
    const bool recovery = raw_ordlog(typed->settings);
    // Raw recovery tests drive explicitly committed rows and close boundaries.
    if (recovery)
        typed->script_emitted = true;
    if (typed->stream_code == StreamCode::kFortsTradeRepl || recovery) {
        const auto server =
            scenario.trade_server_lifenum ? scenario.trade_server_lifenum : typed->connection->trade_lifenum;
        std::optional<std::uint32_t> requested;
        const auto marker = typed->open_settings.find("lifenum=");
        if (marker != std::string::npos) {
            const auto start = marker + 8;
            const auto value =
                std::string_view(typed->open_settings).substr(start, typed->open_settings.find(';', start) - start);
            std::uint32_t parsed_life{};
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), parsed_life);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size())
                return kCgErrInvalidArgument;
            requested = parsed_life;
        }
        if (requested && *requested > server) {
            typed->state = kStateError;
            return kCgErrOk;
        }
        if (!requested || *requested != server) {
            // Revisions from an older epoch cannot trim the replacement history.
            for (auto& plan : typed->message_plans)
                plan.revision_floor.reset();
            CgDataLifeNum life{.life_number = server, .flags = 0};
            if (const auto result = emit_simple_message(*typed, kCgMsgP2replLifenum, &life, sizeof(life));
                result != kCgErrOk)
                return result;
        }
    }
    return emit_simple_message(*typed, kCgMsgOpen);
}

std::uint32_t cg_lsn_close(void* listener) {
    if (listener == nullptr) {
        return kCgErrInvalidArgument;
    }
    auto* typed = static_cast<FakeListener*>(listener);
    typed->state = kStateClosed;
    ++successful_closes[2];
    return kCgErrOk;
}

std::uint32_t cg_lsn_getstate(void* listener, std::uint32_t* state) {
    if (fake_flag(Option::LsnGetstateInternal))
        return kCgErrInternal;
    if (listener == nullptr || state == nullptr) {
        return kCgErrInvalidArgument;
    }
    auto* value = static_cast<FakeListener*>(listener);
    *state = value->reply_listener && fake_flag(Option::ReplyError) ? kStateError : value->state;
    return kCgErrOk;
}

std::uint32_t cg_lsn_getscheme(void* listener, void** schemeptr) {
    if (listener == nullptr || schemeptr == nullptr) {
        return kCgErrInvalidArgument;
    }
    auto* typed = static_cast<FakeListener*>(listener);
    *schemeptr = typed->scheme == nullptr ? nullptr : &typed->scheme->desc;
    return typed->scheme == nullptr ? kCgErrIncorrectState : kCgErrOk;
}

std::uint32_t cg_pub_new(void* conn, const char* settings, void** pubptr) {
    if (scenario.publisher_create_result)
        return scenario.publisher_create_result;
    if (conn == nullptr || settings == nullptr || pubptr == nullptr) {
        return kCgErrInvalidArgument;
    }
    if (fake_flag(Option::DisablePublisher)) {
        return kCgErrInvalidArgument;
    }
    auto* publisher = new FakePublisher{};
    publisher->connection = static_cast<FakeConnection*>(conn);
    publisher->settings = settings;
    *pubptr = publisher;
    return kCgErrOk;
}

std::uint32_t cg_pub_open(void* publisher, const char* settings) {
    if (const auto result = configured_result(Option::PublisherOpenResult); result != kCgErrOk)
        return result;
    if (publisher == nullptr) {
        return kCgErrInvalidArgument;
    }
    auto* typed = static_cast<FakePublisher*>(publisher);
    typed->state = kStateActive;
    typed->scheme = fake_trading_scheme(false);
    if (fake_flag(Option::PublisherLayoutOffsetMismatch))
        ++typed->scheme->messages.front()->fields.front()->desc.offset;
    return kCgErrOk;
}

std::uint32_t cg_pub_close(void* publisher) {
    if (publisher == nullptr) {
        return kCgErrInvalidArgument;
    }
    static_cast<FakePublisher*>(publisher)->state = kStateClosed;
    ++successful_closes[3];
    return kCgErrOk;
}

std::uint32_t cg_pub_destroy(void* publisher) {
    if (publisher == nullptr) {
        return kCgErrInvalidArgument;
    }
    delete static_cast<FakePublisher*>(publisher);
    return kCgErrOk;
}

std::uint32_t cg_pub_getstate(void* publisher, std::uint32_t* state) {
    if (fake_flag(Option::PubGetstateInternal))
        return kCgErrInternal;
    if (publisher == nullptr || state == nullptr) {
        return kCgErrInvalidArgument;
    }
    *state = fake_flag(Option::PublisherClosed)  ? kStateClosed
             : fake_flag(Option::PublisherError) ? kStateError
                                                 : static_cast<FakePublisher*>(publisher)->state;
    return kCgErrOk;
}

std::uint32_t cg_pub_getscheme(void* publisher, void** schemeptr) {
    if (publisher == nullptr || schemeptr == nullptr)
        return kCgErrInvalidArgument;
    auto* typed = static_cast<FakePublisher*>(publisher);
    if (typed->state != kStateActive || !typed->scheme)
        return kCgErrIncorrectState;
    *schemeptr = &typed->scheme->desc;
    return kCgErrOk;
}

std::uint32_t cg_pub_msgnew(void* publisher, std::uint32_t, const void* id, void** msgptr) {
    ++g_pub_msgnew_calls;
    if (publisher == nullptr || id == nullptr || msgptr == nullptr) {
        return kCgErrInvalidArgument;
    }
    if (const auto result = configured_result(Option::PubMsgnewResult); result != kCgErrOk) {
        return result;
    }
    auto* owned = new FakePublisherMessage{};
    owned->name = static_cast<const char*>(id);
    owned->payload.resize(publisher_payload_size(owned->name));
    owned->message.type = kCgMsgData;
    owned->message.data_size = owned->payload.size();
    owned->message.data = owned->payload.data();
    owned->message.msg_name = owned->name.c_str();
    *msgptr = &owned->message;
    g_publisher_messages.emplace(*msgptr, owned);
    if (fake_flag(Option::ExitAfterMsgnew))
        ::_exit(73);
    return kCgErrOk;
}

static bool fol_dtc_ledger_has(const official_cgate99::AddOrder& wire) {
    const auto expected = std::to_string(wire.ext_id) + '\n' + std::to_string(wire.isin_id) +
                          "\nBRK1C01\nfol-offline-owner\n" + wire.compliance_id[0] + '\n';
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(fol_runner_dtc_ledger, error)) {
        if (entry.path().filename().string().starts_with('.') || !entry.is_regular_file())
            continue;
        std::ifstream record(entry.path());
        if (std::string(std::istreambuf_iterator<char>(record), {}) == expected)
            return true;
    }
    return false;
}

static bool fol_matrix_apply(std::string_view name, const CgMsgData& posted, std::ostream& details, bool reject_del) {
    const auto text = [](const auto& field) { return std::string(field, strnlen(field, sizeof(field))); };
    const auto decode = [&](auto& wire) {
        if (!posted.data || posted.data_size != sizeof(wire))
            return false;
        std::memcpy(&wire, posted.data, sizeof(wire));
        return text(wire.broker_code) == "BRK1";
    };
    const auto working = [](const auto& order) { return order.present && !order.cancelled && !order.filled; };
    fol_matrix_cancelled_count = 0;
    if (name == "AddOrder") {
        official_cgate99::AddOrder wire{};
        if (!decode(wire) || wire.isin_id != 1001 || text(wire.client_code) != "C01" || wire.dir < 1 || wire.dir > 2 ||
            wire.type < 1 || wire.type > 2 || wire.amount != 1 || wire.ext_id < 100 || wire.ext_id >= 110)
            return false;
        if (!fol_runner_dtc_ledger.empty()) {
            // Observe the final record at cg_pub_post, before any order or post log mutation.
            const auto recorded = fol_dtc_ledger_has(wire);
            details << " ledger_before_post=" << recorded;
            if (!recorded)
                return false;
        }
        auto& order = fol_runner_orders[wire.ext_id - 100];
        if (order.present)
            return false;
        const auto price = text(wire.price);
        order = {.id = fol_matrix_next_id++,
                 .ext_id = wire.ext_id,
                 .price = price,
                 .dir = wire.dir,
                 .amount = wire.amount,
                 .present = true,
                 .cancelled = wire.type == 2,
                 .filled = price == "103000",
                 .revision = 1};
        fol_runner_reply_id = order.id;
        details << " dir=" << wire.dir << " type=" << wire.type << " price=" << price << " id=" << order.id;
        return true;
    }
    if (name == "MoveOrder") {
        official_cgate99::MoveOrder wire{};
        if (!decode(wire) || wire.isin_id != 1001 || text(wire.client_code) != "C01" || wire.regime != 3 ||
            wire.amount1 != 1 || wire.order_id2 != 0)
            return false;
        const auto order = std::ranges::find_if(fol_runner_orders, [&](const auto& entry) {
            return working(entry) && entry.id == wire.order_id1 && entry.ext_id == wire.ext_id1;
        });
        if (order == fol_runner_orders.end())
            return false;
        order->id = fol_matrix_next_id++;
        order->price = text(wire.price1);
        ++order->revision;
        fol_runner_reply_id = order->id;
        details << " target=" << wire.order_id1 << " price=" << order->price << " id=" << order->id;
        return true;
    }
    if (name == "DelOrder") {
        official_cgate99::DelOrder wire{};
        if (!decode(wire) || wire.isin_id != 1001 || text(wire.client_code) != "C01")
            return false;
        const auto order =
            std::ranges::find_if(fol_runner_orders, [&](const auto& e) { return working(e) && e.id == wire.order_id; });
        if (order == fol_runner_orders.end())
            return false;
        details << " target=" << wire.order_id;
        if (reject_del) {
            details << " fixture_cancel_rejected=1";
            return true;
        }
        order->cancelled = true;
        ++order->revision;
        fol_matrix_cancelled_count = 1;
        return true;
    }
    if (name == "DelUserOrders") {
        official_cgate99::DelUserOrders wire{};
        if (!decode(wire) || wire.isin_id != 1001 || text(wire.code) != "C01" || wire.buy_sell != 3 ||
            wire.instrument_mask != 1 || wire.ext_id != 0)
            return false;
        for (auto& order : fol_runner_orders)
            if (working(order)) {
                order.cancelled = true;
                ++order.revision;
                ++fol_matrix_cancelled_count;
            }
        details << " isin=" << wire.isin_id << " ext_id=" << wire.ext_id << " cancelled=" << fol_matrix_cancelled_count;
        return true;
    }
    return false;
}

std::uint32_t cg_pub_post(void* publisher, void* message, std::uint32_t flags) {
    last_post_started_steady_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    ++g_pub_post_calls;
    if (fake_flag(Option::ExitAfterPost))
        ::_exit(73);
    if (publisher == nullptr || message == nullptr) {
        return kCgErrInvalidArgument;
    }
    auto result = configured_result(Option::PubPostResult);
    const auto* posted = static_cast<CgMsgData*>(message);
    const auto* bytes = static_cast<const std::byte*>(posted->data);
    bool reject_fixture_del = false;
    if (!fol_runner_profile.empty()) {
        const std::string_view name = posted->msg_name ? posted->msg_name : "";
        const auto text = [](const auto& field) { return std::string(field, strnlen(field, sizeof(field))); };
        bool valid{};
        std::ostringstream details;
        if (fol_matrix_profile()) {
            reject_fixture_del =
                name == "DelOrder" && std::filesystem::exists(fol_runner_control.parent_path() / "fol-hold-del");
            valid = fol_matrix_apply(name, *posted, details, reject_fixture_del);
            details << " post_ns=" << last_post_started_steady_ns;
        } else if (name == "AddOrder" && bytes && posted->data_size == sizeof(official_cgate99::AddOrder)) {
            official_cgate99::AddOrder wire{};
            std::memcpy(&wire, bytes, sizeof(wire));
            auto& fol_runner_order = fol_runner_orders[wire.ext_id == 101 ? 1 : 0];
            valid = !fol_runner_order.present && wire.isin_id == 1001 && wire.dir == 1 && wire.amount == 1 &&
                    text(wire.price) == "102500" && (wire.ext_id == 100 || wire.ext_id == 101) &&
                    text(wire.broker_code) == "BRK1" && text(wire.client_code) == "C01";
            if (valid) {
                fol_runner_order.present = true;
                fol_runner_order.ext_id = wire.ext_id;
                fol_runner_reply_id = fol_runner_order.id;
                ++fol_runner_order.revision;
            }
        } else if (name == "MoveOrder" && bytes && posted->data_size == sizeof(official_cgate99::MoveOrder)) {
            official_cgate99::MoveOrder wire{};
            std::memcpy(&wire, bytes, sizeof(wire));
            valid = fol_runner_order.present && !fol_runner_order.cancelled && wire.order_id1 == 20003 &&
                    wire.amount1 == 1 && wire.regime == 3 && text(wire.price1) == "102000" && wire.ext_id1 == 100;
            if (valid) {
                fol_runner_order.id = 20004;
                fol_runner_order.price = "102000";
            }
        } else if (name == "DelOrder" && bytes && posted->data_size == sizeof(official_cgate99::DelOrder)) {
            official_cgate99::DelOrder wire{};
            std::memcpy(&wire, bytes, sizeof(wire));
            for (auto& order : fol_runner_orders)
                if (order.present && wire.order_id == order.id) {
                    valid = true;
                    order.cancelled = true;
                    ++order.revision;
                }
        }
        std::ofstream journal(fol_runner_posts, std::ios::app);
        journal << name << " wire_valid=" << valid << " bytes=" << posted->data_size << details.str() << '\n';
        journal.flush();
        if (!valid || !journal)
            result = kCgErrInvalidArgument;
        else {
            if (!fol_matrix_profile())
                ++fol_runner_order.revision;
            if (fol_matrix_profile() && name == "DelUserOrders") {
                fol_matrix_bulk = MatrixBulk::ReplyPending;
            } else {
                auto* connection = static_cast<FakePublisher*>(publisher)->connection;
                for (auto* listener : connection->listeners)
                    if (listener && (listener->stream_code == StreamCode::kFortsTradeRepl ||
                                     listener->stream_code == StreamCode::kFortsUserorderbookRepl))
                        listener->script_emitted = false;
            }
        }
    }
    posted_commands.push_back(
        {.name = posted->msg_name ? posted->msg_name : "",
         .user_id = posted->user_id,
         .result = result,
         .payload = bytes ? std::vector<std::byte>(bytes, bytes + posted->data_size) : std::vector<std::byte>{}});
    if (scenario.suppress_auto_replies)
        return result;
    if (result == kCgErrOk && (flags & 1U) != 0U) {
        const auto* typed_publisher = static_cast<FakePublisher*>(publisher);
        const auto* typed_message = static_cast<CgMsgData*>(message);
        const std::string_view message_name =
            typed_message->msg_name == nullptr ? std::string_view{} : typed_message->msg_name;
        const bool add = message_name == "AddOrder";
        const bool recovery = message_name == "DelUserOrders";
        const bool move = message_name == "MoveOrder";
        if ((recovery && fake_flag(Option::CancelAfterRecovery)) ||
            (message_name == "DelOrder" && fake_flag(Option::CancelAfterDel))) {
            g_cancel_after_cleanup = true;
            for (auto* listener : typed_publisher->connection->listeners) {
                if (listener != nullptr && !listener->reply_listener) {
                    listener->script_emitted = false;
                }
            }
        }
        if (add && persistent_order_session()) {
            ++g_persistent_order_epoch;
            g_cancel_after_cleanup = false;
            for (auto* listener : typed_publisher->connection->listeners) {
                if (listener != nullptr && !listener->reply_listener)
                    listener->script_emitted = false;
            }
        }
        auto reply_message_id = add ? 179U : recovery ? 186U : move ? 176U : 177U;
        const auto* family = option(Option::PubReplyFamily);
        if (family != nullptr) {
            if (std::string_view(family) == "add") {
                reply_message_id = 179U;
            } else if (std::string_view(family) == "del") {
                reply_message_id = 177U;
            } else if (std::string_view(family) == "recovery") {
                reply_message_id = 186U;
            } else if (std::string_view(family) == "move") {
                reply_message_id = 176U;
            } else if (std::string_view(family) == "99") {
                reply_message_id = 99;
            } else if (std::string_view(family) == "100") {
                reply_message_id = 100;
            } else if (std::string_view(family) == "wrong") {
                reply_message_id = add ? 177U : 179U;
            }
        }
        auto reply_payload = make_trade_reply(message_name);
        if (reject_fixture_del)
            write_reply_scalar(reply_payload, 0, std::int32_t{99});
        if (reply_message_id == 99) {
            reply_payload.assign(140, std::byte{});
            write_reply_scalar(reply_payload, 0, std::int32_t{30});
            write_reply_scalar(reply_payload, 4, std::int32_t{1000});
            std::memcpy(reply_payload.data() + 8, "FLOOD", 5);
        } else if (reply_message_id == 100) {
            reply_payload.assign(260, std::byte{});
            const auto code = fake_flag(Option::SystemZeroCode) ? 0 : 1;
            write_reply_scalar(reply_payload, 0, static_cast<std::int32_t>(code));
            std::memcpy(reply_payload.data() + 4, "SYSTEM", 6);
        }
        if (fake_flag(Option::PubReplyMalformed) && !reply_payload.empty()) {
            reply_payload.resize(3);
        }
        typed_publisher->connection->pending_replies.push_back({
            .message_id = reply_message_id,
            .message_name = add        ? "AddOrderReply"
                            : recovery ? "DelUserOrdersReply"
                            : move     ? "MoveOrderReply"
                                       : "DelOrderReply",
            .user_id = typed_message->user_id,
            .payload = reply_payload,
            .timed_out = configured_reply_timeout() || (add && fake_flag(Option::PubReplyTimeoutAddOnly)) ||
                         (message_name == "DelOrder" && fake_flag(Option::PubReplyTimeoutDel)) ||
                         (message_name == "DelUserOrders" && fake_flag(Option::PubReplyTimeoutRecovery)),
        });
        if (fake_flag(Option::PubDuplicateReply)) {
            auto contradictory = reply_payload;
            if (add &&
                contradictory.size() >= 4 + sizeof(official_cgate99::FORTS_MSG179::message) + sizeof(std::int64_t)) {
                std::int64_t order_id = 0;
                std::memcpy(&order_id, contradictory.data() + 4 + sizeof(official_cgate99::FORTS_MSG179::message),
                            sizeof(order_id));
                ++order_id;
                std::memcpy(contradictory.data() + 4 + sizeof(official_cgate99::FORTS_MSG179::message), &order_id,
                            sizeof(order_id));
            }
            typed_publisher->connection->pending_replies.push_back({
                .message_id = reply_message_id,
                .message_name = add        ? "AddOrderReply"
                                : recovery ? "DelUserOrdersReply"
                                : move     ? "MoveOrderReply"
                                           : "DelOrderReply",
                .user_id = typed_message->user_id,
                .payload = std::move(contradictory),
                .timed_out = configured_reply_timeout() || (add && fake_flag(Option::PubReplyTimeoutAddOnly)) ||
                             (message_name == "DelOrder" && fake_flag(Option::PubReplyTimeoutDel)) ||
                             (message_name == "DelUserOrders" && fake_flag(Option::PubReplyTimeoutRecovery)),
            });
        }
    }
    return result;
}

std::uint32_t cg_pub_msgfree(void*, void* message) {
    ++g_pub_msgfree_calls;
    if (message == nullptr) {
        return kCgErrInvalidArgument;
    }
    const auto found = g_publisher_messages.find(message);
    if (found == g_publisher_messages.end()) {
        return kCgErrInvalidArgument;
    }
    auto* owned = found->second;
    g_publisher_messages.erase(found);
    const auto result = configured_result(Option::PubMsgfreeResult);
    delete owned;
    return result;
}

std::uint32_t cg_getstr(const char* type, const void* data, char* buffer, std::size_t* buffer_size) {
    if (data == nullptr || buffer_size == nullptr) {
        return kCgErrInvalidArgument;
    }

    std::string text;
    if (type && std::string_view(type) == "d16.5") {
        moex::plaza2::public_wire::Bcd16_5 bytes{};
        std::memcpy(bytes.data(), data, bytes.size());
        const auto formatted = format_d16_5(bytes);
        if (!formatted.has_value())
            return kCgErrInvalidArgument;
        text = *formatted;
    } else if (type && std::string_view(type) == "d16.8") {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        if (bytes[0] != 8 || bytes[1] != 16)
            return kCgErrInvalidArgument;
        std::uint64_t units{};
        for (std::size_t i = 2; i < 10; ++i) {
            const auto pair = i == 2 ? (bytes[i] & 0x7FU) : bytes[i];
            if (pair > 99)
                return kCgErrInvalidArgument;
            units = units * 100 + pair;
        }
        const auto scale = moex::plaza2::cgate::kPlaza2LotVolumeScale;
        text = (bytes[2] & 0x80U ? "-" : "") + std::to_string(units / scale) + "." +
               std::to_string(scale + units % scale).substr(1);
    } else if (type &&
               (std::string_view(type) == "i8" || std::string_view(type) == "i4" || std::string_view(type) == "i1")) {
        if (std::string_view(type) == "i8") {
            std::int64_t v{};
            std::memcpy(&v, data, sizeof(v));
            text = std::to_string(v);
        } else if (std::string_view(type) == "i4") {
            std::int32_t v{};
            std::memcpy(&v, data, sizeof(v));
            text = std::to_string(v);
        } else {
            std::int8_t v{};
            std::memcpy(&v, data, sizeof(v));
            text = std::to_string(v);
        }
    } else
        text = copy_c_string(static_cast<const char*>(data), 32);
    const auto required_size = text.size() + 1;
    if (buffer == nullptr || *buffer_size < required_size) {
        *buffer_size = required_size;
        return kCgErrBufferTooSmall;
    }

    std::memcpy(buffer, text.data(), text.size());
    buffer[text.size()] = '\0';
    *buffer_size = required_size;
    return kCgErrOk;
}

} // extern "C"

extern "C" void moex_fake_reset_publisher_counts() {
    g_pub_msgnew_calls = 0;
    g_pub_post_calls = 0;
    g_pub_msgfree_calls = 0;
    g_env_open_count = 0;
    g_conn_new_count = 0;
}
extern "C" std::uint64_t moex_fake_publisher_count(std::uint32_t which) {
    return which == 0 ? g_pub_msgnew_calls : which == 1 ? g_pub_post_calls : g_pub_msgfree_calls;
}
extern "C" std::uint64_t moex_fake_environment_open_count() {
    return g_env_open_count;
}
extern "C" std::uint64_t moex_fake_status_open_count() {
    return g_status_open_count;
}
extern "C" std::uint64_t moex_fake_connection_new_count() {
    return g_conn_new_count;
}

extern "C" void moex_fake_scenario(const fixture::Scenario* value) {
    scenario = value ? *value : fixture::Scenario{};
    full_refdata_count = 1;
}
extern "C" void moex_fake_refdata_count(std::uint64_t count) {
    full_refdata_count = std::clamp<std::uint64_t>(count, 1, 100000);
}
extern "C" void moex_fake_option(Option key, const char* value) {
    scenario.options[static_cast<std::size_t>(key)] = value ? value : "";
}
extern "C" void moex_fake_connection_settings(std::string* out) {
    if (out)
        *out = last_connection_settings;
}
extern "C" void moex_fake_listener_open_settings(StreamCode stream, std::string* out) {
    if (out)
        *out = last_listener_open_settings[stream];
}
extern "C" void moex_fake_listener_settings(StreamCode stream, std::string* out) {
    if (out)
        *out = last_listener_settings[stream];
}

extern "C" void moex_fake_enqueue(const fixture::Event* value) {
    if (value)
        queued_events.push_back(*value);
}
extern "C" void moex_fake_commands(std::vector<fixture::PostedCommand>* value) {
    if (value)
        *value = posted_commands;
}
extern "C" std::uint64_t moex_fake_process_count() {
    return process_calls;
}
extern "C" void moex_fake_successful_closes(std::array<std::uint64_t, 4>* counts) {
    if (counts)
        *counts = successful_closes;
}
extern "C" std::uint32_t moex_fake_last_process_timeout() {
    return last_process_timeout;
}
extern "C" std::int64_t moex_fake_last_post_started_steady_ns() {
    return last_post_started_steady_ns;
}
extern "C" std::uint64_t moex_fake_listener_opens(StreamCode stream) {
    return listener_opens[stream];
}
extern "C" std::uint64_t moex_fake_listener_handles(StreamCode stream) {
    return listener_handles[stream];
}
extern "C" void moex_fake_trade_open_settings(std::string* settings) {
    if (settings)
        *settings = last_trade_open_settings;
}
