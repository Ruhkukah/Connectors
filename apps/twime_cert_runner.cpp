#include "moex/twime_trade/twime_cert_scenario_runner.hpp"
#include "moex/twime_trade/twime_cl_ord_id_store.hpp"
#include "moex/twime_trade/twime_live_order_check.hpp"
#include "moex/twime_trade/twime_heartbeat_gaps.hpp"
#include "moex/twime_trade/twime_live_order_script.hpp"
#include "moex/twime_trade/twime_live_session_runner.hpp"
#include "moex/twime_trade/twime_manual_operator_gate.hpp"
#include "moex/twime_trade/twime_session.hpp"
#include "moex/twime_trade/transport/twime_credential_provider.hpp"
#include "moex/twime_trade/transport/twime_credential_redaction.hpp"
#include "moex/twime_trade/transport/twime_endpoint_resolver.hpp"
#include "moex/twime_trade/transport/twime_test_network_gate.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct RunnerArgs {
    std::string scenario_id;
    fs::path output_dir;

    std::string profile_id;
    std::string endpoint_host;
    std::uint16_t endpoint_port{0};
    bool external_test_endpoint_enabled{false};
    bool require_explicit_runtime_arm{true};
    bool block_production_like_hostnames{true};
    bool block_private_nonlocal_networks_by_default{false};
    bool armed_test_network{false};
    bool armed_test_session{false};
    bool validate_only{false};
    std::string credentials_source{"none"};
    std::string credentials_env_var;
    std::string credentials_file;
    bool reconnect_enabled{false};
    std::uint32_t max_reconnect_attempts{3};
    std::uint32_t establish_deadline_ms{10000};
    std::uint32_t graceful_terminate_timeout_ms{3000};
    std::uint32_t connect_timeout_ms{10000};
    std::uint32_t terminate_timeout_ms{3000};

    // twime_live_test_order_place_cancel only. Kept as text and checked together in make_order_check_plan.
    bool armed_test_order_send{false};
    std::string order_security_id;
    std::string order_side;
    std::string order_price;
    std::string order_account;
    std::string order_cl_ord_id;
    std::uint32_t order_response_timeout_ms{5000};
    // Both order scenarios: the login's durable ClOrdID mark (TwimeClOrdIdStore). Required.
    std::string cl_ord_id_file;
    // Allows a ClOrdID mark file that does not exist yet: only for a login's very first order run. Without it a
    // missing mark file stops the run, because a lost, restored or alternate file could repeat ClOrdIDs.
    bool cl_ord_id_file_create{false};
    // twime_live_test_order_script only.
    std::string order_script;
    std::uint32_t order_max_quantity{1};
    // twime_live_test_session_heartbeat: how long to keep the session open once heartbeats flow.
    std::uint32_t hold_ms{0};
    // KeepaliveInterval sent in Establish (certification step 1.1 uses 10000); MOEX accepts 1000 to 60000.
    std::uint32_t keepalive_ms{1000};
    // twime_live_test_session_heartbeat with --hold-ms: one operator RetransmitRequest once Active (step 2.8).
    std::uint64_t retransmit_from{0};
    std::uint32_t retransmit_count{0};
    std::string replay_mode;
};

constexpr std::string_view kOrderCheckScenario = "twime_live_test_order_place_cancel";
constexpr std::string_view kOrderScriptScenario = "twime_live_test_order_script";
constexpr std::uint32_t kMaxOrderQuantity = 1000; // iceberg orders on TEST need 1000 lots; each run still sets its own --order-max-quantity
constexpr std::uint32_t kMaxHoldMs = 3'600'000;

std::string escape_json(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (const auto ch : value) {
        switch (ch) {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
            break;
        case '\n':
            out += "\\n";
            break;
        default:
            out.push_back(ch);
            break;
        }
    }
    return out;
}

bool parse_bool_flag(std::string_view value) {
    return value == "1" || value == "true" || value == "TRUE" || value == "yes" || value == "on";
}

std::optional<std::uint16_t> parse_port(std::string_view value) {
    try {
        const auto parsed = std::stoul(std::string(value));
        if (parsed > 65535U) {
            return std::nullopt;
        }
        return static_cast<std::uint16_t>(parsed);
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<std::uint32_t> parse_u32(std::string_view value) {
    try {
        return static_cast<std::uint32_t>(std::stoul(std::string(value)));
    } catch (...) {
        return std::nullopt;
    }
}

std::string state_name(moex::twime_trade::TwimeSessionState state) {
    using moex::twime_trade::TwimeSessionState;
    switch (state) {
    case TwimeSessionState::Created:
        return "Created";
    case TwimeSessionState::Connecting:
        return "Connecting";
    case TwimeSessionState::Establishing:
        return "Establishing";
    case TwimeSessionState::Active:
        return "Active";
    case TwimeSessionState::Terminating:
        return "Terminating";
    case TwimeSessionState::Terminated:
        return "Terminated";
    case TwimeSessionState::Rejected:
        return "Rejected";
    case TwimeSessionState::Faulted:
        return "Faulted";
    case TwimeSessionState::Recovering:
        return "Recovering";
    }
    return "Unknown";
}

void write_lines(const fs::path& path, const std::vector<std::string>& lines) {
    std::ofstream out(path);
    for (const auto& line : lines) {
        out << line << '\n';
    }
}

void write_summary_json(const fs::path& path, const std::vector<std::pair<std::string, std::string>>& fields) {
    std::ofstream out(path);
    out << "{\n";
    for (std::size_t index = 0; index < fields.size(); ++index) {
        out << "  \"" << escape_json(fields[index].first) << "\": \"" << escape_json(fields[index].second) << "\"";
        out << (index + 1 == fields.size() ? "\n" : ",\n");
    }
    out << "}\n";
}

bool is_live_session_scenario(std::string_view scenario_id) {
    return scenario_id.rfind("twime_live_test_session_", 0) == 0 || scenario_id == kOrderCheckScenario ||
           scenario_id == kOrderScriptScenario;
}

bool order_flags_given(const RunnerArgs& args) {
    return args.armed_test_order_send || !args.order_security_id.empty() || !args.order_side.empty() ||
           !args.order_price.empty() || !args.order_account.empty() || !args.order_cl_ord_id.empty() ||
           !args.order_script.empty() || args.order_max_quantity != 1 || !args.cl_ord_id_file.empty() ||
           args.cl_ord_id_file_create;
}

struct OrderCheckPlan {
    moex::twime_trade::TwimeNewOrderParams order;
    std::uint64_t cl_ord_id{0};
};

// Every field is required; nothing is defaulted except the ClOrdID, which comes from the wall clock in
// milliseconds so that each run is above the last one.
std::optional<OrderCheckPlan> make_order_check_plan(const RunnerArgs& args, std::string& error) {
    OrderCheckPlan plan;
    try {
        std::size_t used = 0;
        const auto security_id = std::stol(args.order_security_id, &used);
        if (used != args.order_security_id.size() || security_id <= 0 ||
            security_id > std::numeric_limits<std::int32_t>::max()) {
            throw std::invalid_argument("security id");
        }
        plan.order.security_id = static_cast<std::int32_t>(security_id);
    } catch (...) {
        error = "--order-security-id must be a positive SecurityID";
        return std::nullopt;
    }

    if (args.order_side == "buy") {
        plan.order.side = moex::twime_trade::TwimeOrderSide::Buy;
    } else if (args.order_side == "sell") {
        plan.order.side = moex::twime_trade::TwimeOrderSide::Sell;
    } else {
        error = "--order-side must be buy or sell";
        return std::nullopt;
    }

    const auto price = moex::twime_trade::twime_parse_decimal5(args.order_price);
    if (!price.has_value()) {
        error = "--order-price must be a decimal price with at most 5 decimals";
        return std::nullopt;
    }
    plan.order.price_mantissa = *price;

    if (args.order_account.size() != 7 ||
        !std::all_of(args.order_account.begin(), args.order_account.end(),
                     [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) != 0; })) {
        error = "--order-account must be the 7-character client code";
        return std::nullopt;
    }
    plan.order.account = args.order_account;
    plan.order.quantity = 1;
    plan.order.time_in_force = moex::twime_trade::TwimeOrderTimeInForce::Day;

    if (args.order_cl_ord_id.empty()) {
        plan.cl_ord_id = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
                .count());
    } else {
        try {
            std::size_t used = 0;
            plan.cl_ord_id = std::stoull(args.order_cl_ord_id, &used);
            if (used != args.order_cl_ord_id.size() || plan.cl_ord_id == 0) {
                throw std::invalid_argument("cl_ord_id");
            }
        } catch (...) {
            error = "--order-cl-ord-id must be a positive integer";
            return std::nullopt;
        }
    }
    return plan;
}

std::vector<std::pair<std::string, std::string>> order_plan_fields(const OrderCheckPlan& plan) {
    return {
        {"security_id", std::to_string(plan.order.security_id)},
        {"side", plan.order.side == moex::twime_trade::TwimeOrderSide::Buy ? "buy" : "sell"},
        {"price", moex::twime_trade::twime_format_decimal5(plan.order.price_mantissa)},
        {"quantity", "1"},
        {"time_in_force", "Day"},
        {"order_cl_ord_id", std::to_string(plan.cl_ord_id)},
    };
}

std::optional<RunnerArgs> parse_args(int argc, char** argv) {
    RunnerArgs args;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--scenario-id" && index + 1 < argc) {
            args.scenario_id = argv[++index];
            continue;
        }
        if (argument == "--output-dir" && index + 1 < argc) {
            args.output_dir = argv[++index];
            continue;
        }
        if (argument == "--profile-id" && index + 1 < argc) {
            args.profile_id = argv[++index];
            continue;
        }
        if (argument == "--endpoint-host" && index + 1 < argc) {
            args.endpoint_host = argv[++index];
            continue;
        }
        if (argument == "--endpoint-port" && index + 1 < argc) {
            const auto parsed = parse_port(argv[++index]);
            if (!parsed.has_value()) {
                std::cerr << "invalid --endpoint-port value\n";
                return std::nullopt;
            }
            args.endpoint_port = *parsed;
            continue;
        }
        if (argument == "--external-test-endpoint-enabled" && index + 1 < argc) {
            args.external_test_endpoint_enabled = parse_bool_flag(argv[++index]);
            continue;
        }
        if (argument == "--require-explicit-runtime-arm" && index + 1 < argc) {
            args.require_explicit_runtime_arm = parse_bool_flag(argv[++index]);
            continue;
        }
        if (argument == "--block-production-like-hostnames" && index + 1 < argc) {
            args.block_production_like_hostnames = parse_bool_flag(argv[++index]);
            continue;
        }
        if (argument == "--block-private-nonlocal-networks" && index + 1 < argc) {
            args.block_private_nonlocal_networks_by_default = parse_bool_flag(argv[++index]);
            continue;
        }
        if (argument == "--armed-test-network") {
            args.armed_test_network = true;
            continue;
        }
        if (argument == "--armed-test-session") {
            args.armed_test_session = true;
            continue;
        }
        if (argument == "--validate-only") {
            args.validate_only = true;
            continue;
        }
        if (argument == "--credentials-source" && index + 1 < argc) {
            args.credentials_source = argv[++index];
            continue;
        }
        if (argument == "--credentials-env-var" && index + 1 < argc) {
            args.credentials_env_var = argv[++index];
            continue;
        }
        if (argument == "--credentials-file" && index + 1 < argc) {
            args.credentials_file = argv[++index];
            continue;
        }
        if (argument == "--reconnect-enabled" && index + 1 < argc) {
            args.reconnect_enabled = parse_bool_flag(argv[++index]);
            continue;
        }
        if (argument == "--max-reconnect-attempts" && index + 1 < argc) {
            const auto parsed = parse_u32(argv[++index]);
            if (!parsed.has_value()) {
                std::cerr << "invalid --max-reconnect-attempts value\n";
                return std::nullopt;
            }
            args.max_reconnect_attempts = *parsed;
            continue;
        }
        if (argument == "--establish-deadline-ms" && index + 1 < argc) {
            const auto parsed = parse_u32(argv[++index]);
            if (!parsed.has_value()) {
                std::cerr << "invalid --establish-deadline-ms value\n";
                return std::nullopt;
            }
            args.establish_deadline_ms = *parsed;
            continue;
        }
        if (argument == "--graceful-terminate-timeout-ms" && index + 1 < argc) {
            const auto parsed = parse_u32(argv[++index]);
            if (!parsed.has_value()) {
                std::cerr << "invalid --graceful-terminate-timeout-ms value\n";
                return std::nullopt;
            }
            args.graceful_terminate_timeout_ms = *parsed;
            continue;
        }
        if (argument == "--connect-timeout-ms" && index + 1 < argc) {
            const auto parsed = parse_u32(argv[++index]);
            if (!parsed.has_value()) {
                std::cerr << "invalid --connect-timeout-ms value\n";
                return std::nullopt;
            }
            args.connect_timeout_ms = *parsed;
            continue;
        }
        if (argument == "--terminate-timeout-ms" && index + 1 < argc) {
            const auto parsed = parse_u32(argv[++index]);
            if (!parsed.has_value()) {
                std::cerr << "invalid --terminate-timeout-ms value\n";
                return std::nullopt;
            }
            args.terminate_timeout_ms = *parsed;
            continue;
        }
        if (argument == "--armed-test-order-send") {
            args.armed_test_order_send = true;
            continue;
        }
        if (argument == "--order-security-id" && index + 1 < argc) {
            args.order_security_id = argv[++index];
            continue;
        }
        if (argument == "--order-side" && index + 1 < argc) {
            args.order_side = argv[++index];
            continue;
        }
        if (argument == "--order-price" && index + 1 < argc) {
            args.order_price = argv[++index];
            continue;
        }
        if (argument == "--order-account" && index + 1 < argc) {
            args.order_account = argv[++index];
            continue;
        }
        if (argument == "--order-cl-ord-id" && index + 1 < argc) {
            args.order_cl_ord_id = argv[++index];
            continue;
        }
        if (argument == "--cl-ord-id-file" && index + 1 < argc) {
            args.cl_ord_id_file = argv[++index];
            continue;
        }
        if (argument == "--cl-ord-id-file-create") {
            args.cl_ord_id_file_create = true;
            continue;
        }
        if (argument == "--order-script" && index + 1 < argc) {
            args.order_script = argv[++index];
            continue;
        }
        if (argument == "--order-max-quantity" && index + 1 < argc) {
            const auto parsed = parse_u32(argv[++index]);
            if (!parsed.has_value() || *parsed == 0 || *parsed > kMaxOrderQuantity) {
                std::cerr << "invalid --order-max-quantity value (1 to " << kMaxOrderQuantity << ")\n";
                return std::nullopt;
            }
            args.order_max_quantity = *parsed;
            continue;
        }
        if (argument == "--hold-ms" && index + 1 < argc) {
            const auto parsed = parse_u32(argv[++index]);
            if (!parsed.has_value() || *parsed > kMaxHoldMs) {
                std::cerr << "invalid --hold-ms value (at most " << kMaxHoldMs << ")\n";
                return std::nullopt;
            }
            args.hold_ms = *parsed;
            continue;
        }
        if (argument == "--keepalive-ms" && index + 1 < argc) {
            const auto parsed = parse_u32(argv[++index]);
            if (!parsed.has_value() || *parsed < 1000 || *parsed > 60000) {
                std::cerr << "invalid --keepalive-ms value (1000 to 60000)\n";
                return std::nullopt;
            }
            args.keepalive_ms = *parsed;
            continue;
        }
        if (argument == "--replay-mode" && index + 1 < argc) {
            const std::string mode = argv[++index];
            if (!args.replay_mode.empty() || (mode != "last-five" && mode != "recovery")) {
                std::cerr << "invalid --replay-mode (last-five or recovery)\n";
                return std::nullopt;
            }
            args.replay_mode = mode;
            continue;
        }
        if (argument == "--retransmit-from" && index + 1 < argc) {
            const auto parsed = parse_u32(argv[++index]);
            if (!parsed.has_value() || *parsed == 0) {
                std::cerr << "invalid --retransmit-from value\n";
                return std::nullopt;
            }
            args.retransmit_from = *parsed;
            continue;
        }
        if (argument == "--retransmit-count" && index + 1 < argc) {
            const auto parsed = parse_u32(argv[++index]);
            if (!parsed.has_value() || *parsed == 0 || *parsed > 10) {
                std::cerr << "invalid --retransmit-count value (1 to 10)\n";
                return std::nullopt;
            }
            args.retransmit_count = *parsed;
            continue;
        }
        if (argument == "--order-response-timeout-ms" && index + 1 < argc) {
            const auto parsed = parse_u32(argv[++index]);
            if (!parsed.has_value() || *parsed == 0) {
                std::cerr << "invalid --order-response-timeout-ms value\n";
                return std::nullopt;
            }
            args.order_response_timeout_ms = *parsed;
            continue;
        }
        std::cerr << "unknown argument: " << argument << '\n';
        return std::nullopt;
    }

    if (args.output_dir.empty()) {
        std::cerr << "missing --output-dir\n";
        return std::nullopt;
    }

    const bool scenario_mode = !args.scenario_id.empty();
    const bool profile_mode = !args.profile_id.empty();
    if (!scenario_mode && !profile_mode) {
        std::cerr << "provide --scenario-id and/or --profile-id\n";
        return std::nullopt;
    }

    if (profile_mode && (args.endpoint_host.empty() || args.endpoint_port == 0)) {
        std::cerr << "profile mode requires --endpoint-host and --endpoint-port\n";
        return std::nullopt;
    }

    return args;
}

moex::twime_trade::transport::TwimeCredentialConfig make_credential_config(const RunnerArgs& args) {
    using moex::twime_trade::transport::TwimeCredentialConfig;
    using moex::twime_trade::transport::TwimeCredentialSource;

    TwimeCredentialConfig config;
    if (args.credentials_source == "env") {
        config.source = TwimeCredentialSource::Env;
        config.env_var = args.credentials_env_var;
    } else if (args.credentials_source == "file") {
        config.source = TwimeCredentialSource::File;
        config.file_path = args.credentials_file;
    } else {
        config.source = TwimeCredentialSource::None;
    }
    return config;
}

int run_scenario_mode(const RunnerArgs& args) {
    const auto scenario = moex::twime_trade::TwimeCertScenarioRunner::builtin(args.scenario_id);
    if (!scenario.has_value()) {
        std::cerr << "unknown TWIME synthetic scenario: " << args.scenario_id << '\n';
        return 2;
    }

    const auto result = moex::twime_trade::TwimeCertScenarioRunner{}.run(*scenario);
    if (!result.error_message.empty()) {
        std::cerr << "scenario failed: " << result.error_message << '\n';
        return 1;
    }

    fs::create_directories(args.output_dir);
    const auto log_path = args.output_dir / (args.scenario_id + ".cert.log");
    write_lines(log_path, result.cert_log_lines);

    write_summary_json(args.output_dir / (args.scenario_id + ".summary.json"),
                       {
                           {"scenario_id", result.scenario_id},
                           {"title", result.title},
                           {"final_state", state_name(result.final_state)},
                           {"event_count", std::to_string(result.events.size())},
                           {"log_path", log_path.string()},
                       });

    std::cout << "synthetic TWIME cert log emitted: " << log_path << '\n';
    return 0;
}

// Moves the first ClOrdID above every one the login's mark file says may have been used. Validation only reads
// the file; a live run locks it and reserves the first block.
std::optional<std::uint64_t> durable_first_cl_ord_id(const RunnerArgs& args, std::uint64_t floor,
                                                     std::unique_ptr<moex::twime_trade::TwimeClOrdIdStore>& store,
                                                     std::string& error) {
    if (args.cl_ord_id_file.empty()) {
        error = "--cl-ord-id-file is required: it keeps the login's ClOrdIDs from repeating across runs";
        return std::nullopt;
    }
    std::error_code exists_error;
    const bool mark_exists = fs::exists(args.cl_ord_id_file, exists_error);
    if (exists_error) {
        error = "cannot check the ClOrdID file " + args.cl_ord_id_file + ": " + exists_error.message();
        return std::nullopt;
    }
    if (!mark_exists && !args.cl_ord_id_file_create) {
        error = "the ClOrdID file " + args.cl_ord_id_file +
                " does not exist; a lost, restored or alternate mark file could repeat ClOrdIDs. "
                "Only for a login's first order run, add --cl-ord-id-file-create";
        return std::nullopt;
    }
    store = std::make_unique<moex::twime_trade::TwimeClOrdIdStore>(args.cl_ord_id_file);
    const auto first = args.validate_only ? store->peek(floor) : store->start(floor);
    if (!first.has_value()) {
        error = "ClOrdID file: " + store->error();
    }
    return first;
}

int run_order_check(const RunnerArgs& args, const moex::twime_trade::transport::TwimeTcpConfig& tcp_config,
                    const moex::twime_trade::transport::TwimeCredentialConfig& credential_config,
                    const std::string& credentials, std::vector<std::string> log_lines, const fs::path& log_path,
                    const fs::path& summary_path) {
    namespace twime = moex::twime_trade;
    const auto blocked = [&](const std::string& reason) {
        log_lines.push_back("order_check_blocked=" + reason);
        write_lines(log_path, log_lines);
        write_summary_json(summary_path, {
                                             {"profile_id", args.profile_id},
                                             {"mode", "live_test_order"},
                                             {"scenario_id", std::string(kOrderCheckScenario)},
                                             {"status", "blocked"},
                                             {"reason", reason},
                                             {"log_path", log_path.string()},
                                         });
        std::cerr << reason << '\n';
        return 1;
    };

    const auto gate =
        twime::TwimeManualOperatorGate::validate_test_order_send(tcp_config, tcp_config.runtime_arm_state);
    if (!gate.allowed) {
        return blocked(gate.reason);
    }
    std::string plan_error;
    auto plan = make_order_check_plan(args, plan_error);
    if (!plan.has_value()) {
        return blocked(plan_error);
    }
    std::unique_ptr<twime::TwimeClOrdIdStore> cl_ord_id_store;
    const auto first_cl_ord_id = durable_first_cl_ord_id(args, plan->cl_ord_id, cl_ord_id_store, plan_error);
    if (!first_cl_ord_id.has_value()) {
        return blocked(plan_error);
    }
    plan->cl_ord_id = *first_cl_ord_id;

    log_lines.push_back("[TEST-ORDER-SEND-ARMED]");
    std::string plan_line = "order_plan";
    for (const auto& [key, value] : order_plan_fields(*plan)) {
        plan_line += " " + key + "=" + value;
    }
    log_lines.push_back(plan_line);

    if (args.validate_only) {
        log_lines.push_back("validate_only=true");
        write_lines(log_path, log_lines);
        std::vector<std::pair<std::string, std::string>> fields{
            {"profile_id", args.profile_id},
            {"mode", "live_test_order"},
            {"scenario_id", std::string(kOrderCheckScenario)},
            {"status", "validated"},
        };
        for (auto& field : order_plan_fields(*plan)) {
            fields.push_back(std::move(field));
        }
        fields.emplace_back("log_path", log_path.string());
        write_summary_json(summary_path, fields);
        std::cout << "TWIME order check validated, nothing sent: " << log_path << '\n';
        return 0;
    }

    twime::TwimeLiveSessionConfig live_config;
    live_config.session.session_id = args.profile_id;
    live_config.session.keepalive_interval_ms = args.keepalive_ms;
    live_config.session.credentials = credentials.empty() ? "LOGIN" : credentials;
    live_config.tcp = tcp_config;
    live_config.credentials = credential_config;
    // Never reconnects: a second session could not tell what the first one left behind.
    live_config.policy.reconnect_enabled = false;
    live_config.policy.establish_deadline_ms = args.establish_deadline_ms;
    live_config.policy.graceful_terminate_timeout_ms = args.graceful_terminate_timeout_ms;

    twime::TwimeSessionClock clock(0);
    twime::TwimeFileSessionPersistenceStore persistence_store(args.output_dir / "state");
    twime::TwimeLiveSessionRunner runner(live_config, persistence_store, clock);
    twime::TwimeLiveOrderCheck check(
        {
            .order = plan->order,
            .first_cl_ord_id = plan->cl_ord_id,
            .session_active_timeout_ms = args.connect_timeout_ms,
            .response_timeout_ms = args.order_response_timeout_ms,
            .close_timeout_ms = args.terminate_timeout_ms,
            .cl_ord_id_store = cl_ord_id_store.get(),
        },
        runner, clock);

    if (check.start()) {
        // A backstop for the loop itself; the check's own timeouts end it well before this.
        const auto hard_stop =
            std::chrono::steady_clock::now() +
            std::chrono::milliseconds(static_cast<std::uint64_t>(args.connect_timeout_ms) +
                                      2ULL * args.order_response_timeout_ms + args.terminate_timeout_ms + 10000ULL);
        while (check.poll_once()) {
            if (std::chrono::steady_clock::now() >= hard_stop) {
                log_lines.push_back("order check stopped at its time limit; the connection is closed");
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    const auto& result = check.result();
    log_lines.insert(log_lines.end(), runner.operator_log_lines().begin(), runner.operator_log_lines().end());
    log_lines.insert(log_lines.end(), check.log_lines().begin(), check.log_lines().end());
    log_lines.insert(log_lines.end(), runner.cert_log_lines().begin(), runner.cert_log_lines().end());
    write_lines(log_path, log_lines);

    const auto elapsed = [](std::uint64_t from_ms, std::uint64_t to_ms) {
        return from_ms != 0 && to_ms >= from_ms ? std::to_string(to_ms - from_ms) : std::string{};
    };
    std::vector<std::pair<std::string, std::string>> fields{
        {"profile_id", args.profile_id},
        {"mode", "live_test_order"},
        {"scenario_id", std::string(kOrderCheckScenario)},
        {"outcome", std::string(twime::twime_live_order_check_outcome_name(result.outcome))},
        {"detail", result.detail},
    };
    for (auto& field : order_plan_fields(*plan)) {
        fields.push_back(std::move(field));
    }
    fields.insert(fields.end(),
                  {
                      {"order_sent", result.order_cl_ord_id != 0 ? "true" : "false"},
                      {"order_id", std::to_string(result.order_id)},
                      {"cancel_cl_ord_id", std::to_string(result.cancel_cl_ord_id)},
                      {"reject_code", std::to_string(result.reject_code)},
                      {"filled_qty", std::to_string(result.filled_qty)},
                      {"cancelled_qty", std::to_string(result.cancelled_qty)},
                      {"refused_submit_status",
                       result.refused_submit_status.has_value()
                           ? std::string(twime::twime_order_submit_status_name(*result.refused_submit_status))
                           : std::string{}},
                      {"order_answer_ms", elapsed(result.order_sent_ms, result.order_answered_ms)},
                      {"cancel_answer_ms", elapsed(result.cancel_sent_ms, result.cancel_answered_ms)},
                      {"session_closed_cleanly", result.session_closed_cleanly ? "true" : "false"},
                      {"final_state", state_name(runner.session().state())},
                      {"bytes_read", std::to_string(runner.health_snapshot().bytes_read)},
                      {"bytes_written", std::to_string(runner.health_snapshot().bytes_written)},
                      {"log_path", log_path.string()},
                  });
    write_summary_json(summary_path, fields);

    if (result.outcome != twime::TwimeLiveOrderCheckOutcome::PlacedAndCancelled) {
        std::cerr << "TWIME order check outcome " << twime::twime_live_order_check_outcome_name(result.outcome) << ": "
                  << result.detail << '\n';
        return 1;
    }
    std::cout << "TWIME order check placed and cancelled one order: " << log_path << '\n';
    return 0;
}

int run_order_script(const RunnerArgs& args, const moex::twime_trade::transport::TwimeTcpConfig& tcp_config,
                     const moex::twime_trade::transport::TwimeCredentialConfig& credential_config,
                     const std::string& credentials, std::vector<std::string> log_lines, const fs::path& log_path,
                     const fs::path& summary_path) {
    namespace twime = moex::twime_trade;
    const auto blocked = [&](const std::string& reason) {
        log_lines.push_back("order_script_blocked=" + reason);
        write_lines(log_path, log_lines);
        write_summary_json(summary_path, {
                                             {"profile_id", args.profile_id},
                                             {"mode", "live_test_order_script"},
                                             {"scenario_id", std::string(kOrderScriptScenario)},
                                             {"status", "blocked"},
                                             {"reason", reason},
                                             {"log_path", log_path.string()},
                                         });
        std::cerr << reason << '\n';
        return 1;
    };

    const auto gate =
        twime::TwimeManualOperatorGate::validate_test_order_send(tcp_config, tcp_config.runtime_arm_state);
    if (!gate.allowed) {
        return blocked(gate.reason);
    }
    if (!args.order_side.empty() || !args.order_price.empty()) {
        return blocked("--order-side and --order-price belong to " + std::string(kOrderCheckScenario) +
                       "; the script states each order");
    }
    if (args.order_script.empty()) {
        return blocked("--order-script is required");
    }
    std::ifstream script_file(args.order_script);
    if (!script_file) {
        return blocked("cannot read --order-script " + args.order_script);
    }
    std::stringstream script_text;
    script_text << script_file.rdbuf();
    const auto parsed = twime::twime_parse_order_script(script_text.str());
    if (!parsed.error.empty()) {
        return blocked("order script: " + parsed.error);
    }

    // The same checks as the one-order check for the fields they share.
    RunnerArgs plan_args = args;
    plan_args.order_side = "buy";
    plan_args.order_price = "1";
    std::string plan_error;
    const auto plan = make_order_check_plan(plan_args, plan_error);
    if (!plan.has_value()) {
        return blocked(plan_error);
    }
    std::unique_ptr<twime::TwimeClOrdIdStore> cl_ord_id_store;
    const auto first_cl_ord_id = durable_first_cl_ord_id(args, plan->cl_ord_id, cl_ord_id_store, plan_error);
    if (!first_cl_ord_id.has_value()) {
        return blocked(plan_error);
    }

    twime::TwimeLiveOrderScriptConfig config{
        .security_id = plan->order.security_id,
        .account = plan->order.account,
        .steps = parsed.steps,
        .first_cl_ord_id = *first_cl_ord_id,
        .max_quantity = args.order_max_quantity,
        .max_steps = 200,
        .session_active_timeout_ms = args.connect_timeout_ms,
        .response_timeout_ms = args.order_response_timeout_ms,
        .close_timeout_ms = args.terminate_timeout_ms,
        .cl_ord_id_store = cl_ord_id_store.get(),
    };
    for (const auto& step : config.steps) {
        if ((step.action == twime::TwimeScriptAction::New && step.quantity > config.max_quantity) ||
            step.replace_quantity > config.max_quantity) {
            return blocked("quantity above --order-max-quantity " + std::to_string(config.max_quantity) + ": " +
                           step.text);
        }
    }

    log_lines.push_back("[TEST-ORDER-SEND-ARMED]");
    log_lines.push_back("order_script security_id=" + std::to_string(config.security_id) +
                        " steps=" + std::to_string(config.steps.size()) +
                        " first_cl_ord_id=" + std::to_string(config.first_cl_ord_id) +
                        " max_quantity=" + std::to_string(config.max_quantity));
    for (std::size_t i = 0; i < config.steps.size(); ++i) {
        log_lines.push_back("order_script_step " + std::to_string(i + 1) + ": " + config.steps[i].text);
    }

    if (args.validate_only) {
        log_lines.push_back("validate_only=true");
        write_lines(log_path, log_lines);
        write_summary_json(summary_path, {
                                             {"profile_id", args.profile_id},
                                             {"mode", "live_test_order_script"},
                                             {"scenario_id", std::string(kOrderScriptScenario)},
                                             {"status", "validated"},
                                             {"security_id", std::to_string(config.security_id)},
                                             {"steps", std::to_string(config.steps.size())},
                                             {"first_cl_ord_id", std::to_string(config.first_cl_ord_id)},
                                             {"log_path", log_path.string()},
                                         });
        std::cout << "TWIME order script validated, nothing sent: " << log_path << '\n';
        return 0;
    }

    twime::TwimeLiveSessionConfig live_config;
    live_config.session.session_id = args.profile_id;
    live_config.session.keepalive_interval_ms = args.keepalive_ms;
    live_config.session.credentials = credentials.empty() ? "LOGIN" : credentials;
    live_config.tcp = tcp_config;
    live_config.credentials = credential_config;
    // Never reconnects: a second session could not tell what the first one left behind.
    live_config.policy.reconnect_enabled = false;
    live_config.policy.establish_deadline_ms = args.establish_deadline_ms;
    live_config.policy.graceful_terminate_timeout_ms = args.graceful_terminate_timeout_ms;

    twime::TwimeSessionClock clock(0);
    twime::TwimeFileSessionPersistenceStore persistence_store(args.output_dir / "state");
    twime::TwimeLiveSessionRunner runner(live_config, persistence_store, clock);
    twime::TwimeLiveOrderScript script(config, runner, clock);

    if (script.start()) {
        // A backstop for the loop itself: every step, a clean-up cancel for each order, settling and the close.
        // Wait steps add their own length, or the backstop would close the connection with orders resting.
        const std::uint64_t per_request = 2ULL * args.order_response_timeout_ms + config.settle_timeout_ms;
        std::uint64_t waits_ms = 0;
        for (const auto& step : config.steps) {
            waits_ms += step.wait_ms;
        }
        const auto hard_stop =
            std::chrono::steady_clock::now() +
            std::chrono::milliseconds(static_cast<std::uint64_t>(args.connect_timeout_ms) +
                                      per_request * config.steps.size() + waits_ms + args.terminate_timeout_ms +
                                      10000ULL);
        while (script.poll_once()) {
            if (std::chrono::steady_clock::now() >= hard_stop) {
                log_lines.push_back("order script stopped at its time limit; the connection is closed");
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    const auto& result = script.result();
    log_lines.insert(log_lines.end(), runner.operator_log_lines().begin(), runner.operator_log_lines().end());
    log_lines.insert(log_lines.end(), script.log_lines().begin(), script.log_lines().end());
    log_lines.insert(log_lines.end(), runner.cert_log_lines().begin(), runner.cert_log_lines().end());
    write_lines(log_path, log_lines);

    std::vector<std::pair<std::string, std::string>> fields{
        {"profile_id", args.profile_id},
        {"mode", "live_test_order_script"},
        {"scenario_id", std::string(kOrderScriptScenario)},
        {"outcome", result.passed ? "passed" : "failed"},
        {"detail", result.detail},
        {"security_id", std::to_string(config.security_id)},
        {"first_cl_ord_id", std::to_string(config.first_cl_ord_id)},
    };
    for (std::size_t i = 0; i < result.steps.size(); ++i) {
        const auto& step = result.steps[i];
        const auto prefix = "step_" + std::to_string(i + 1);
        fields.emplace_back(prefix, step.text);
        fields.emplace_back(prefix + "_outcome", std::string(twime::twime_script_step_outcome_name(step.outcome)));
        fields.emplace_back(prefix + "_observed", step.observed);
        fields.emplace_back(prefix + "_cl_ord_id", std::to_string(step.cl_ord_id));
        fields.emplace_back(prefix + "_order_id", std::to_string(step.order_id));
        fields.emplace_back(prefix + "_answer_ms", std::to_string(step.answer_ms));
    }
    std::string resting;
    for (const auto id : result.orders_possibly_resting) {
        resting += (resting.empty() ? "" : " ") + std::to_string(id);
    }
    fields.insert(fields.end(), {
                                    {"cleanup_cancels_sent", std::to_string(result.cleanup_cancels_sent)},
                                    {"cleanup_cancels_confirmed", std::to_string(result.cleanup_cancels_confirmed)},
                                    {"orders_possibly_resting", resting},
                                    {"outcome_unknown", result.outcome_unknown ? "true" : "false"},
                                    {"bought_qty", std::to_string(result.bought_qty)},
                                    {"sold_qty", std::to_string(result.sold_qty)},
                                    {"net_position", std::to_string(result.net_position)},
                                    {"session_closed_cleanly", result.session_closed_cleanly ? "true" : "false"},
                                    {"final_state", state_name(runner.session().state())},
                                    {"bytes_read", std::to_string(runner.health_snapshot().bytes_read)},
                                    {"bytes_written", std::to_string(runner.health_snapshot().bytes_written)},
                                    {"log_path", log_path.string()},
                                });
    write_summary_json(summary_path, fields);
    if (!result.passed) {
        std::cerr << "TWIME order script failed: " << result.detail << '\n';
        return 1;
    }
    std::cout << "TWIME order script passed: " << log_path << '\n';
    return 0;
}

int run_profile_mode(const RunnerArgs& args) {
    namespace transport = moex::twime_trade::transport;

    transport::TwimeTcpConfig tcp_config;
    tcp_config.environment = transport::TwimeTcpEnvironment::Test;
    tcp_config.endpoint.host = args.endpoint_host;
    tcp_config.endpoint.port = args.endpoint_port;
    tcp_config.test_network_gate.external_test_endpoint_enabled = args.external_test_endpoint_enabled;
    tcp_config.test_network_gate.require_explicit_runtime_arm = args.require_explicit_runtime_arm;
    tcp_config.test_network_gate.block_production_like_hostnames = args.block_production_like_hostnames;
    tcp_config.test_network_gate.block_private_nonlocal_networks_by_default =
        args.block_private_nonlocal_networks_by_default;
    tcp_config.runtime_arm_state.test_network_armed = args.armed_test_network;
    tcp_config.runtime_arm_state.test_session_armed = args.armed_test_session;
    tcp_config.runtime_arm_state.test_order_send_armed = args.armed_test_order_send;

    const auto validation =
        transport::TwimeTestNetworkGate(tcp_config.runtime_arm_state, tcp_config).validate_before_open();
    const auto credential_config = make_credential_config(args);
    const bool require_credentials =
        args.external_test_endpoint_enabled || !transport::twime_is_explicit_loopback_host(args.endpoint_host);
    const auto credentials = transport::load_twime_credentials(credential_config);

    fs::create_directories(args.output_dir);
    const auto log_path = args.output_dir / (args.profile_id + ".cert.log");
    const auto summary_path = args.output_dir / (args.profile_id + ".summary.json");

    std::vector<std::string> log_lines;
    log_lines.push_back(transport::format_twime_test_network_banner(args.armed_test_network) +
                        " profile_id=" + args.profile_id);
    if (args.armed_test_session) {
        log_lines.push_back("[TEST-SESSION-ARMED]");
    }
    log_lines.push_back("endpoint_host=" + args.endpoint_host + " port=" + std::to_string(args.endpoint_port));
    log_lines.push_back("endpoint_validation=" + validation.summary);

    if (!validation.allowed) {
        write_lines(log_path, log_lines);
        write_summary_json(summary_path,
                           {
                               {"profile_id", args.profile_id},
                               {"mode", "test_endpoint_validation"},
                               {"status", "blocked"},
                               {"reason", validation.summary},
                               {"error_code", std::to_string(static_cast<unsigned>(validation.error_code))},
                               {"log_path", log_path.string()},
                           });
        std::cerr << validation.summary << '\n';
        return 1;
    }

    if (require_credentials && !credentials.has_value()) {
        log_lines.push_back("credentials=" + transport::redact_twime_credentials("") + " [REDACTED_CREDENTIALS]");
        write_lines(log_path, log_lines);
        write_summary_json(
            summary_path, {
                              {"profile_id", args.profile_id},
                              {"mode", "test_endpoint_validation"},
                              {"status", "missing_credentials"},
                              {"reason", "external test-network mode requires credentials from local env/file sources"},
                              {"log_path", log_path.string()},
                          });
        std::cerr << "external test-network mode requires credentials from local env/file sources\n";
        return 1;
    }

    if (credentials.has_value()) {
        log_lines.push_back("credentials=" + transport::redact_twime_credentials(credentials->credentials) +
                            " [REDACTED_CREDENTIALS]");
    }

    const std::string scenario_id = args.scenario_id.empty() ? "twime_live_test_session_establish" : args.scenario_id;
    const bool live_session = is_live_session_scenario(scenario_id);
    if (!args.validate_only && live_session && !transport::twime_is_explicit_loopback_host(args.endpoint_host) &&
        !args.armed_test_session) {
        write_lines(log_path, log_lines);
        write_summary_json(summary_path, {
                                             {"profile_id", args.profile_id},
                                             {"mode", "live_test_session"},
                                             {"status", "blocked"},
                                             {"reason", "external TWIME test session requires --armed-test-session"},
                                             {"log_path", log_path.string()},
                                         });
        std::cerr << "external TWIME test session requires --armed-test-session\n";
        return 1;
    }

    const bool order_check = scenario_id == kOrderCheckScenario;
    const bool order_script = scenario_id == kOrderScriptScenario;
    if (order_flags_given(args) && !order_check && !order_script) {
        const std::string reason = "order flags apply only to scenarios " + std::string(kOrderCheckScenario) + " and " +
                                   std::string(kOrderScriptScenario);
        write_lines(log_path, log_lines);
        write_summary_json(summary_path, {
                                             {"profile_id", args.profile_id},
                                             {"mode", "live_test_session"},
                                             {"status", "blocked"},
                                             {"reason", reason},
                                             {"log_path", log_path.string()},
                                         });
        std::cerr << reason << '\n';
        return 1;
    }
    if (order_check && (!args.order_script.empty() || args.order_max_quantity != 1)) {
        const std::string reason =
            "--order-script and --order-max-quantity belong to " + std::string(kOrderScriptScenario);
        write_lines(log_path, log_lines);
        write_summary_json(summary_path, {
                                             {"profile_id", args.profile_id},
                                             {"mode", "live_test_order"},
                                             {"status", "blocked"},
                                             {"reason", reason},
                                             {"log_path", log_path.string()},
                                         });
        std::cerr << reason << '\n';
        return 1;
    }
    if (args.hold_ms != 0 && scenario_id != "twime_live_test_session_heartbeat") {
        std::cerr << "--hold-ms applies only to twime_live_test_session_heartbeat\n";
        return 1;
    }
    const bool recovery = args.replay_mode == "recovery";
    if ((!args.replay_mode.empty() && (args.hold_ms == 0 || args.retransmit_from != 0)) ||
        recovery != (args.profile_id == "twime_test_t0_recovery")) {
        std::cerr << "use a dedicated T0 recovery profile for Recovery, and one replay mode per hold\n";
        return 1;
    }
    if ((args.retransmit_from != 0) != (args.retransmit_count != 0) ||
        (args.retransmit_from != 0 && args.hold_ms == 0)) {
        std::cerr << "--retransmit-from and --retransmit-count go together, with --hold-ms\n";
        return 1;
    }
    if (order_script) {
        return run_order_script(args, tcp_config, credential_config,
                                credentials.has_value() ? credentials->credentials : std::string{},
                                std::move(log_lines), log_path, summary_path);
    }
    if (order_check) {
        return run_order_check(args, tcp_config, credential_config,
                               credentials.has_value() ? credentials->credentials : std::string{}, std::move(log_lines),
                               log_path, summary_path);
    }

    if (args.validate_only) {
        log_lines.push_back("validate_only=true");
        write_lines(log_path, log_lines);
        write_summary_json(summary_path, {
                                             {"profile_id", args.profile_id},
                                             {"mode", "test_endpoint_validation"},
                                             {"status", "validated"},
                                             {"log_path", log_path.string()},
                                         });
        std::cout << "TWIME test endpoint validation passed: " << log_path << '\n';
        return 0;
    }

    moex::twime_trade::TwimeLiveSessionConfig live_config;
    live_config.session.session_id = args.profile_id;
    live_config.session.keepalive_interval_ms = args.keepalive_ms;
    live_config.session.credentials = credentials.has_value() ? credentials->credentials : "LOGIN";
    if (recovery) {
        live_config.session.recovery_mode = moex::twime_trade::TwimeRecoveryMode::FullRecoveryService;
    }
    live_config.tcp = tcp_config;
    live_config.credentials = credential_config;
    live_config.policy.reconnect_enabled = args.reconnect_enabled;
    live_config.policy.max_reconnect_attempts = args.max_reconnect_attempts;
    live_config.policy.establish_deadline_ms = args.establish_deadline_ms;
    live_config.policy.graceful_terminate_timeout_ms = args.graceful_terminate_timeout_ms;

    moex::twime_trade::TwimeSessionClock clock(0);
    moex::twime_trade::TwimeFileSessionPersistenceStore persistence_store(args.output_dir / "state");
    moex::twime_trade::TwimeLiveSessionRunner runner(live_config, persistence_store, clock);

    const auto start_result = runner.start();
    if (!start_result.ok) {
        log_lines.insert(log_lines.end(), runner.operator_log_lines().begin(), runner.operator_log_lines().end());
        write_lines(log_path, log_lines);
        write_summary_json(summary_path, {
                                             {"profile_id", args.profile_id},
                                             {"mode", live_session ? "live_test_session" : "test_endpoint_connect"},
                                             {"status", "blocked"},
                                             {"reason", start_result.message},
                                             {"log_path", log_path.string()},
                                         });
        std::cerr << start_result.message << '\n';
        return 1;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(args.connect_timeout_ms);
    bool success = false;
    std::string failure_reason;

    while (std::chrono::steady_clock::now() < deadline) {
        const auto poll_result = runner.poll_once();
        if (!poll_result.ok) {
            failure_reason = poll_result.message;
            break;
        }

        const auto state = runner.health_snapshot().state;
        if (scenario_id == "twime_live_test_session_reject") {
            if (state == moex::twime_trade::TwimeSessionState::Rejected) {
                success = true;
                break;
            }
        } else if (scenario_id == "twime_live_test_session_reconnect_disabled") {
            if (state == moex::twime_trade::TwimeSessionState::Faulted) {
                success = true;
                break;
            }
        } else if (scenario_id == "twime_live_test_session_reconnect_enabled") {
            if (runner.session_metrics().reconnect_attempts >= 2) {
                success = true;
                break;
            }
        } else if (scenario_id == "twime_live_test_session_heartbeat") {
            if (state == moex::twime_trade::TwimeSessionState::Active &&
                (runner.health_snapshot().heartbeat_sent > 0 || runner.health_snapshot().heartbeat_received > 0)) {
                success = true;
                break;
            }
        } else {
            if (state == moex::twime_trade::TwimeSessionState::Active) {
                success = true;
                break;
            }
        }

        if (state == moex::twime_trade::TwimeSessionState::Rejected ||
            state == moex::twime_trade::TwimeSessionState::Faulted) {
            failure_reason = "live test session entered terminal failure state";
            break;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // Keeps a heartbeat session open for --hold-ms; any state other than Active ends the hold as a failure.
    std::uint64_t hold_heartbeats_sent = 0;
    std::uint64_t hold_heartbeats_received = 0;
    // Gaps between heartbeats during the hold, ours and the exchange's, measured at the loop's 10 ms poll.
    moex::twime_trade::TwimeHeartbeatGaps sent_gaps;
    moex::twime_trade::TwimeHeartbeatGaps received_gaps;
    const auto hold_start = std::chrono::steady_clock::now();
    const auto hold_ms_now = [&hold_start] {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - hold_start)
                .count());
    };
    auto replay_from = args.retransmit_from;
    auto replay_count = args.retransmit_count;
    bool replay_complete = false;
    if (success && args.hold_ms != 0) {
        const auto hold_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(args.hold_ms);
        const auto sent_before = runner.health_snapshot().heartbeat_sent;
        const auto received_before = runner.health_snapshot().heartbeat_received;
        const auto next = runner.session().sequence_state().next_expected_inbound_seq();
        if (recovery) {
            replay_from = 1;
            replay_count = next > 1 ? static_cast<std::uint32_t>(std::min<std::uint64_t>(1000, next - 1)) : 0;
        } else if (args.replay_mode == "last-five") {
            replay_from = next > 5 ? next - 5 : 0;
            replay_count = 5;
        }
        if (replay_count != 0 || !args.replay_mode.empty()) {
            const auto asked = runner.request_retransmit(replay_from, replay_count);
            if (!asked.ok) {
                failure_reason = "RetransmitRequest: " + asked.message;
                success = false;
            }
        }
        while (success && std::chrono::steady_clock::now() < hold_end) {
            const auto poll_result = runner.poll_once();
            if (!poll_result.ok) {
                failure_reason = "during the hold: " + poll_result.message;
                success = false;
                break;
            }
            if (runner.health_snapshot().state != moex::twime_trade::TwimeSessionState::Active) {
                failure_reason = "the session left Active during the hold: " +
                                 std::string(state_name(runner.health_snapshot().state));
                success = false;
                break;
            }
            sent_gaps.observe(hold_ms_now(), runner.health_snapshot().heartbeat_sent);
            received_gaps.observe(hold_ms_now(), runner.health_snapshot().heartbeat_received);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        hold_heartbeats_sent = runner.health_snapshot().heartbeat_sent - sent_before;
        hold_heartbeats_received = runner.health_snapshot().heartbeat_received - received_before;
        // A clean Terminate can discard an unfinished window. Require its completion before closing.
        if (success && replay_count != 0) {
            replay_complete = !runner.session().retransmission_pending();
            if (!replay_complete) {
                failure_reason = "retransmission incomplete at the end of the hold";
                success = false;
            }
        }
    }

    if (success && args.hold_ms >= 3ULL * args.keepalive_ms &&
        (hold_heartbeats_sent < 2 || hold_heartbeats_received == 0)) {
        success = false;
        failure_reason = "insufficient two-way heartbeat evidence during the hold";
    }
    if (success && args.hold_ms != 0 && sent_gaps.max_ms() >= args.keepalive_ms) {
        success = false;
        failure_reason = "observed outbound heartbeat gap reached the keepalive interval";
    }
    const bool stop_after_active = scenario_id == "twime_live_test_session_establish" ||
                                   scenario_id == "twime_live_test_session_heartbeat" ||
                                   scenario_id == "twime_live_test_session_terminate";
    if (stop_after_active && (success || args.hold_ms != 0)) {
        (void)runner.request_stop();
        const auto terminate_deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(args.terminate_timeout_ms);
        while (std::chrono::steady_clock::now() < terminate_deadline) {
            const auto poll_result = runner.poll_once();
            if (!poll_result.ok) {
                failure_reason = poll_result.message;
                success = false;
                break;
            }
            (void)runner.stop_if_needed();
            if (runner.health_snapshot().state == moex::twime_trade::TwimeSessionState::Terminated) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (success && runner.health_snapshot().state != moex::twime_trade::TwimeSessionState::Terminated) {
            success = false;
            failure_reason = "session did not terminate cleanly before the deadline";
        }
    }

    log_lines.insert(log_lines.end(), runner.operator_log_lines().begin(), runner.operator_log_lines().end());
    log_lines.insert(log_lines.end(), runner.cert_log_lines().begin(), runner.cert_log_lines().end());
    write_lines(log_path, log_lines);
    write_summary_json(summary_path, {
                                         {"profile_id", args.profile_id},
                                         {"mode", live_session ? "live_test_session" : "test_endpoint_connect"},
                                         {"scenario_id", scenario_id},
                                         {"final_state", state_name(runner.health_snapshot().state)},
                                         {"hold_ms", std::to_string(args.hold_ms)},
                                         {"replay_from", std::to_string(replay_from)},
                                         {"replay_count", std::to_string(replay_count)},
                                         {"replay_complete", replay_complete ? "true" : "false"},
                                         {"result", success ? "passed" : "failed"},
                                         {"hold_heartbeats_sent", std::to_string(hold_heartbeats_sent)},
                                         {"hold_heartbeats_received", std::to_string(hold_heartbeats_received)},
                                         {"hold_sent_gap_max_ms", std::to_string(sent_gaps.max_ms())},
                                         {"hold_sent_gap_p99_ms", std::to_string(sent_gaps.percentile_ms(0.99))},
                                         {"hold_sent_gaps_above_900_ms", std::to_string(sent_gaps.count_above(900))},
                                         {"hold_received_gap_max_ms", std::to_string(received_gaps.max_ms())},
                                         {"hold_received_gap_p99_ms",
                                          std::to_string(received_gaps.percentile_ms(0.99))},
                                         {"hold_gap_resolution_ms", "10"},
                                         {"bytes_read", std::to_string(runner.health_snapshot().bytes_read)},
                                         {"bytes_written", std::to_string(runner.health_snapshot().bytes_written)},
                                         {"log_path", log_path.string()},
                                     });

    if (!success) {
        if (failure_reason.empty()) {
            failure_reason = "live test session did not reach the expected scenario outcome";
        }
        std::cerr << failure_reason << '\n';
        return 1;
    }

    std::cout << "TWIME live test session log emitted: " << log_path << '\n';
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const auto args = parse_args(argc, argv);
    if (!args.has_value()) {
        return 2;
    }

    if (!args->profile_id.empty()) {
        return run_profile_mode(*args);
    }
    if (!args->scenario_id.empty()) {
        return run_scenario_mode(*args);
    }
    return 2;
}
