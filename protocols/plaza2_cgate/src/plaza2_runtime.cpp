#include "moex/plaza2/cgate/plaza2_runtime.hpp"
#include "moex/plaza2/cgate/plaza2_replication_tables.hpp"
#include "moex/plaza2/cgate/plaza2_text.hpp"

#include "moex/plaza2/cgate/plaza2_metadata.hpp"
#include "moex/plaza2/cgate/plaza2_public_decode.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <ctime>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <dlfcn.h>

namespace moex::plaza2::cgate {
namespace detail {
std::string sha256_file(const std::filesystem::path&);
}

namespace {

using CgResult = std::uint32_t;
using CgListenerCallback = CgResult (*)(void* conn, void* listener, void* msg, void* data);

constexpr std::uint32_t kCgErrOk = 0;
constexpr std::uint32_t kCgRangeBegin = 131072;
constexpr std::uint32_t kCgErrInternal = kCgRangeBegin;
constexpr std::uint32_t kCgErrInvalidArgument = kCgRangeBegin + 1;
constexpr std::uint32_t kCgErrUnsupported = kCgRangeBegin + 2;
constexpr std::uint32_t kCgErrTimeout = kCgRangeBegin + 3;
constexpr std::uint32_t kCgErrMore = kCgRangeBegin + 4;
constexpr std::uint32_t kCgErrIncorrectState = kCgRangeBegin + 5;
constexpr std::uint32_t kCgErrBufferTooSmall = kCgRangeBegin + 7;
// CGate p2err 36866 / 0x9002: a declared service is temporarily not
// exposed by the remote route. It is not a static listener-name failure.
constexpr std::uint32_t kCgErrServiceUnavailable = 36866;

constexpr std::uint32_t kCgKeyName = 2;
constexpr std::uint32_t kCgPubNeedReply = 1;
constexpr std::uint32_t kCgStateActive = 3;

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

constexpr std::string_view kSchemeFilename = "forts_scheme.ini";
constexpr std::array<std::string_view, 6> kProdConfigFiles = {
    "links_public.prod.ini", "links_public.rezerv.ini", "prod.ini",
    "auth_client.ini",       "client_router.ini",       "router.ini",
};
constexpr std::array<std::string_view, 10> kTestConfigFiles = {
    "links_public.t0.ini",
    "links_public.t1.ini",
    "links_public.game.ini",
    "links_public.custom.ini",
    "t0.ini",
    "t1.ini",
    "game.ini",
    "auth_client.ini",
    "client_router.ini",
    "router.ini",
};
constexpr std::array<std::string_view, 15> kRequiredSymbols = {
    "cg_env_open",   "cg_env_close",    "cg_conn_new",      "cg_conn_destroy",  "cg_conn_open",
    "cg_conn_close", "cg_conn_process", "cg_conn_getstate", "cg_lsn_new",       "cg_lsn_destroy",
    "cg_lsn_open",   "cg_lsn_close",    "cg_lsn_getstate",  "cg_lsn_getscheme", "cg_getstr",
};
constexpr std::array<std::string_view, 14> kRequiredTradingSymbols = {
    "cg_conn_process", "cg_lsn_new",    "cg_lsn_destroy", "cg_lsn_open",    "cg_lsn_close",
    "cg_lsn_getstate", "cg_pub_new",    "cg_pub_open",    "cg_pub_close",   "cg_pub_destroy",
    "cg_pub_getstate", "cg_pub_msgnew", "cg_pub_post",    "cg_pub_msgfree",
};

constexpr std::array<std::string_view, 4> kLibraryFilenameCandidates = {
#if defined(__APPLE__)
    "libcgate.dylib",
    "libcgate.so",
#else
    "libcgate.so",
    "libcgate64.so",
#endif
    "cgate.dll",
    "cgate64.dll",
};

struct RuntimeApi {
    void* library_handle{nullptr};

    CgResult (*env_open)(const char* settings){nullptr};
    CgResult (*env_close)(){nullptr};
    CgResult (*conn_new)(const char* settings, void** connptr){nullptr};
    CgResult (*conn_destroy)(void* conn){nullptr};
    CgResult (*conn_open)(void* conn, const char* settings){nullptr};
    CgResult (*conn_close)(void* conn){nullptr};
    CgResult (*conn_process)(void* conn, std::uint32_t timeout, void* reserved){nullptr};
    CgResult (*conn_getstate)(void* conn, std::uint32_t* state){nullptr};
    CgResult (*lsn_new)(void* conn, const char* settings, CgListenerCallback callback, void* data,
                        void** lsnptr){nullptr};
    CgResult (*lsn_destroy)(void* listener){nullptr};
    CgResult (*lsn_open)(void* listener, const char* settings){nullptr};
    CgResult (*lsn_close)(void* listener){nullptr};
    CgResult (*lsn_getstate)(void* listener, std::uint32_t* state){nullptr};
    CgResult (*lsn_getscheme)(void* listener, void** schemeptr){nullptr};
    CgResult (*pub_new)(void* conn, const char* settings, void** pubptr){nullptr};
    CgResult (*pub_open)(void* publisher, const char* settings){nullptr};
    CgResult (*pub_close)(void* publisher){nullptr};
    CgResult (*pub_destroy)(void* publisher){nullptr};
    CgResult (*pub_getstate)(void* publisher, std::uint32_t* state){nullptr};
    CgResult (*pub_getscheme)(void* publisher, void** schemeptr){nullptr};
    CgResult (*pub_msgnew)(void* publisher, std::uint32_t id_type, const void* id, void** msgptr){nullptr};
    CgResult (*pub_post)(void* publisher, void* msg, std::uint32_t flags){nullptr};
    CgResult (*pub_msgfree)(void* publisher, void* msg){nullptr};
    CgResult (*getstr)(const char* type, const void* data, char* buffer, std::size_t* buffer_size){nullptr};
};

struct RuntimeLibraryCloser {
    void operator()(RuntimeApi* api) const noexcept {
        if (api == nullptr) {
            return;
        }
        if (api->library_handle != nullptr) {
            ::dlclose(api->library_handle);
        }
        delete api;
    }
};

struct CgValuePair {
    CgValuePair* next;
    char* key;
    char* value;
};

struct CgFieldValueDesc {
    CgFieldValueDesc* next;
    char* name;
    char* desc;
    void* value;
    void* mask;
};

struct CgMessageDesc;

struct CgFieldDesc {
    CgFieldDesc* next;
    std::uint32_t id;
    char* name;
    char* desc;
    char* type;
    std::size_t size;
    std::size_t offset;
    void* def_value;
    std::size_t num_values;
    CgFieldValueDesc* values;
    CgValuePair* hints;
    std::size_t max_count;
    CgFieldDesc* count_field;
    CgMessageDesc* type_msg;
};

struct CgIndexFieldDesc {
    CgIndexFieldDesc* next;
    CgFieldDesc* field;
    std::uint32_t sort_order;
};

struct CgIndexDesc {
    CgIndexDesc* next;
    std::size_t num_fields;
    CgIndexFieldDesc* fields;
    char* name;
    char* desc;
    CgValuePair* hints;
};

struct CgMessageDesc {
    CgMessageDesc* next;
    std::size_t size;
    std::size_t num_fields;
    CgFieldDesc* fields;
    std::uint32_t id;
    char* name;
    char* desc;
    CgValuePair* hints;
    std::size_t num_indices;
    CgIndexDesc* indices;
    std::size_t align;
};

struct CgSchemeDesc {
    std::uint32_t scheme_type;
    std::uint32_t features;
    std::size_t num_messages;
    CgMessageDesc* messages;
    CgValuePair* hints;
};

[[nodiscard]] Plaza2Error incompatible_message_layout(std::string_view name, std::string_view reason) {
    return {.code = Plaza2ErrorCode::IncompatibleScheme,
            .message = "incompatible CGate message layout " + std::string(name) + ": " + std::string(reason)};
}

[[nodiscard]] Plaza2Error validate_runtime_message_layouts(const CgSchemeDesc* scheme,
                                                           std::span<const Plaza2MessageLayout> layouts) {
    if (!scheme || !scheme->messages)
        return incompatible_message_layout("scheme", "no message descriptors");
    for (const auto& expected : layouts) {
        const CgMessageDesc* match = nullptr;
        std::size_t count = 0;
        for (auto* message = scheme->messages; message; message = message->next) {
            if (++count > scheme->num_messages)
                return incompatible_message_layout("scheme", "invalid message descriptor list");
            const auto name = message->name ? std::string_view(message->name) : std::string_view{};
            if (name != expected.name && message->id != expected.id)
                continue;
            if (name != expected.name || message->id != expected.id || match)
                return incompatible_message_layout(expected.name, "message name or ID mismatch");
            match = message;
        }
        if (count != scheme->num_messages)
            return incompatible_message_layout("scheme", "invalid message descriptor count");
        if (!match)
            return incompatible_message_layout(expected.name, "missing message");
        if (match->size != expected.size || match->num_fields != expected.fields.size())
            return incompatible_message_layout(expected.name, "message size or field count mismatch");

        const auto* field = match->fields;
        for (const auto& item : expected.fields) {
            if (!field || !field->name || item.name != field->name || !field->type || item.type_token != field->type ||
                item.offset != field->offset || item.size != field->size) {
                return incompatible_message_layout(expected.name,
                                                   std::string(item.name) + " name, type, offset or size mismatch");
            }
            field = field->next;
        }
        if (field)
            return incompatible_message_layout(expected.name, "invalid field descriptor list");
    }
    return {};
}

struct CgMsg {
    std::uint32_t type;
    std::size_t data_size;
    void* data;
    std::int64_t owner_id;
};

struct CgMsgStreamData {
    std::uint32_t type;
    std::size_t data_size;
    void* data;
    std::int64_t owner_id;
    std::size_t msg_index;
    std::uint32_t msg_id;
    const char* msg_name;
    std::int64_t rev;
    std::size_t num_nulls;
    std::uint8_t* nulls;
    std::uint64_t user_id;
};

// Reviewed MOEX CGate 9.3 and 9.9 cgate.h layout: cg_msg_data_t includes
// owner_id and msg_index/msg_id/msg_name/user_id/addr/ref_msg; it has no
// revision or presence-map fields.
struct CgMsgData {
    std::uint32_t type;
    std::size_t data_size;
    void* data;
    std::int64_t owner_id;
    std::size_t msg_index;
    std::uint32_t msg_id;
    const char* msg_name;
    std::uint32_t user_id;
    const char* addr;
    CgMsgData* ref_msg;
};

struct CgTime {
    std::uint16_t year;
    std::uint8_t month;
    std::uint8_t day;
    std::uint8_t hour;
    std::uint8_t minute;
    std::uint8_t second;
    std::uint16_t msec;
};

struct ClearDeletedPayload {
    std::uint32_t table_idx;
    std::int64_t table_rev;
    std::uint32_t flags;
};

struct CgDataLifeNum {
    std::uint32_t life_number;
    std::uint32_t flags;
};

[[nodiscard]] std::string trim_copy(std::string_view value) {
    std::size_t begin = 0;
    while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
        ++begin;
    }
    std::size_t end = value.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
        --end;
    }
    return std::string(value.substr(begin, end - begin));
}

[[nodiscard]] std::string sanitize_token(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (const char ch : value) {
        if (std::isalnum(static_cast<unsigned char>(ch)) != 0) {
            result.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
            continue;
        }
        result.push_back('_');
    }
    while (!result.empty() && result.back() == '_') {
        result.pop_back();
    }
    return result;
}

[[nodiscard]] std::vector<std::string> read_file_lines(const std::filesystem::path& path) {
    std::ifstream input(path);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(std::move(line));
    }
    return lines;
}

[[nodiscard]] std::filesystem::path resolve_optional_path(const std::filesystem::path& root,
                                                          const std::filesystem::path& value) {
    if (value.empty()) {
        return {};
    }
    if (value.is_absolute()) {
        return value;
    }
    return root / value;
}

[[nodiscard]] std::optional<std::filesystem::path>
first_existing_directory(const std::vector<std::filesystem::path>& candidates) {
    for (const auto& candidate : candidates) {
        if (std::filesystem::is_directory(candidate)) {
            return candidate;
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::filesystem::path> resolve_library_path(const Plaza2Settings& settings) {
    const auto explicit_path = resolve_optional_path(settings.runtime_root, settings.library_path);
    if (!explicit_path.empty()) {
        return explicit_path;
    }

    const std::array<std::filesystem::path, 3> candidate_dirs = {
        settings.runtime_root / "bin",
        settings.runtime_root / "lib",
        settings.runtime_root,
    };
    for (const auto& dir : candidate_dirs) {
        for (const auto file_name : kLibraryFilenameCandidates) {
            const auto candidate = dir / file_name;
            if (std::filesystem::exists(candidate)) {
                return candidate;
            }
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::filesystem::path> resolve_scheme_dir(const Plaza2Settings& settings) {
    const auto explicit_dir = resolve_optional_path(settings.runtime_root, settings.scheme_dir);
    if (!explicit_dir.empty()) {
        return explicit_dir;
    }
    return first_existing_directory({
        settings.runtime_root / "scheme",
        settings.runtime_root / "Scheme",
        settings.runtime_root / "ini",
        settings.runtime_root,
    });
}

[[nodiscard]] std::optional<std::filesystem::path> resolve_config_dir(const Plaza2Settings& settings) {
    const auto explicit_dir = resolve_optional_path(settings.runtime_root, settings.config_dir);
    if (!explicit_dir.empty()) {
        return explicit_dir;
    }
    return first_existing_directory({
        settings.runtime_root / "config",
        settings.runtime_root / "cfg",
        settings.runtime_root / "ini",
        settings.runtime_root,
    });
}

[[nodiscard]] std::vector<std::string> collect_present_config_files(const std::filesystem::path& config_dir) {
    std::vector<std::string> present;
    if (!std::filesystem::is_directory(config_dir)) {
        return present;
    }
    for (const auto& entry : std::filesystem::directory_iterator(config_dir)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        if (entry.path().extension() != ".ini") {
            continue;
        }
        present.push_back(entry.path().filename().string());
    }
    std::sort(present.begin(), present.end());
    return present;
}

[[nodiscard]] std::optional<std::filesystem::path> env_open_ini_path(std::string_view settings) {
    constexpr std::string_view kPrefix = "ini=";
    const auto begin = settings.find(kPrefix);
    if (begin == std::string_view::npos) {
        return std::nullopt;
    }
    const auto value_begin = begin + kPrefix.size();
    const auto value_end = settings.find(';', value_begin);
    const auto value = trim_copy(settings.substr(value_begin, value_end - value_begin));
    if (value.empty()) {
        return std::nullopt;
    }
    return std::filesystem::path(value);
}

[[nodiscard]] std::filesystem::path resolve_config_ini_path(const std::filesystem::path& config_dir,
                                                            const std::filesystem::path& ini_path) {
    if (ini_path.is_absolute()) {
        return ini_path;
    }
    const auto direct = config_dir / ini_path;
    if (std::filesystem::exists(direct)) {
        return direct;
    }
    if (ini_path.has_parent_path() && ini_path.begin() != ini_path.end() && *ini_path.begin() == "config") {
        return config_dir / ini_path.filename();
    }
    return direct;
}

[[nodiscard]] std::vector<std::string> expected_config_files_for_settings(const Plaza2Settings& settings) {
    const auto ini_path = env_open_ini_path(settings.env_open_settings);
    if (ini_path.has_value()) {
        return {ini_path->filename().string()};
    }
    auto expected = Plaza2RuntimeProbe::expected_config_filenames(settings.environment);
    return {expected.begin(), expected.end()};
}

[[nodiscard]] std::optional<std::size_t> integer_type_size(std::string_view type_token) {
    if (type_token == "i1" || type_token == "u1") {
        return 1;
    }
    if (type_token == "i2" || type_token == "u2") {
        return 2;
    }
    if (type_token == "i4" || type_token == "u4") {
        return 4;
    }
    if (type_token == "i8" || type_token == "u8") {
        return 8;
    }
    return std::nullopt;
}

[[nodiscard]] bool compatible_runtime_field_type(std::string_view reviewed_type, std::string_view runtime_type) {
    if (reviewed_type == runtime_type) {
        return true;
    }
    const auto reviewed_integer_size = integer_type_size(reviewed_type);
    const auto runtime_integer_size = integer_type_size(runtime_type);
    return reviewed_integer_size.has_value() && runtime_integer_size.has_value() &&
           *reviewed_integer_size == *runtime_integer_size;
}

void push_issue(std::vector<Plaza2ProbeIssue>& issues, Plaza2ProbeIssueCode code, bool fatal, std::string subject,
                std::string message) {
    issues.push_back({
        .code = code,
        .fatal = fatal,
        .subject = std::move(subject),
        .message = std::move(message),
    });
}

[[nodiscard]] Plaza2Compatibility compatibility_from_issues(const std::vector<Plaza2ProbeIssue>& issues) {
    bool has_warning = false;
    for (const auto& issue : issues) {
        if (issue.fatal) {
            return Plaza2Compatibility::Incompatible;
        }
        has_warning = true;
    }
    return has_warning ? Plaza2Compatibility::CompatibleWithWarnings : Plaza2Compatibility::Compatible;
}

[[nodiscard]] std::unique_ptr<RuntimeApi, RuntimeLibraryCloser>
load_runtime_api(const std::filesystem::path& library_path, std::vector<std::string>* resolved_symbols,
                 std::vector<Plaza2ProbeIssue>* issues) {
    int dlopen_flags = RTLD_NOW | RTLD_LOCAL;
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
    // Apple ASan keeps global-variable shadow state for instrumented dylibs
    // across dlclose/dlopen cycles. Keep sanitizer-loaded runtimes resident so
    // repeated TEST fixture hosts do not turn valid metadata reads into stale
    // global-buffer reports; production builds retain normal unloading.
    dlopen_flags |= RTLD_NODELETE;
#endif
#endif
    const auto* handle = ::dlopen(library_path.c_str(), dlopen_flags);
    if (handle == nullptr) {
        if (issues != nullptr) {
            push_issue(*issues, Plaza2ProbeIssueCode::MissingLibrary, true, library_path.string(),
                       std::string("failed to load CGate runtime library: ") + ::dlerror());
        }
        return {};
    }

    auto api = std::unique_ptr<RuntimeApi, RuntimeLibraryCloser>(new RuntimeApi{});
    api->library_handle = const_cast<void*>(handle);
    auto load_symbol = [&](const char* name, auto& target) -> bool {
        void* symbol = ::dlsym(api->library_handle, name);
        if (symbol == nullptr) {
            if (issues != nullptr) {
                push_issue(*issues, Plaza2ProbeIssueCode::MissingSymbol, true, name,
                           std::string("required CGate symbol is missing from runtime library: ") + name);
            }
            return false;
        }
        if (resolved_symbols != nullptr) {
            resolved_symbols->push_back(name);
        }
        target = reinterpret_cast<std::remove_reference_t<decltype(target)>>(symbol);
        return true;
    };
    auto load_optional_symbol = [&](const char* name, auto& target) {
        void* symbol = ::dlsym(api->library_handle, name);
        if (symbol == nullptr) {
            return;
        }
        if (resolved_symbols != nullptr) {
            resolved_symbols->push_back(name);
        }
        target = reinterpret_cast<std::remove_reference_t<decltype(target)>>(symbol);
    };

    bool ok = true;
    ok = load_symbol("cg_env_open", api->env_open) && ok;
    ok = load_symbol("cg_env_close", api->env_close) && ok;
    ok = load_symbol("cg_conn_new", api->conn_new) && ok;
    ok = load_symbol("cg_conn_destroy", api->conn_destroy) && ok;
    ok = load_symbol("cg_conn_open", api->conn_open) && ok;
    ok = load_symbol("cg_conn_close", api->conn_close) && ok;
    ok = load_symbol("cg_conn_process", api->conn_process) && ok;
    ok = load_symbol("cg_conn_getstate", api->conn_getstate) && ok;
    ok = load_symbol("cg_lsn_new", api->lsn_new) && ok;
    ok = load_symbol("cg_lsn_destroy", api->lsn_destroy) && ok;
    ok = load_symbol("cg_lsn_open", api->lsn_open) && ok;
    ok = load_symbol("cg_lsn_close", api->lsn_close) && ok;
    ok = load_symbol("cg_lsn_getstate", api->lsn_getstate) && ok;
    ok = load_symbol("cg_lsn_getscheme", api->lsn_getscheme) && ok;
    ok = load_symbol("cg_getstr", api->getstr) && ok;
    load_optional_symbol("cg_pub_new", api->pub_new);
    load_optional_symbol("cg_pub_open", api->pub_open);
    load_optional_symbol("cg_pub_close", api->pub_close);
    load_optional_symbol("cg_pub_destroy", api->pub_destroy);
    load_optional_symbol("cg_pub_getstate", api->pub_getstate);
    load_optional_symbol("cg_pub_getscheme", api->pub_getscheme);
    load_optional_symbol("cg_pub_msgnew", api->pub_msgnew);
    load_optional_symbol("cg_pub_post", api->pub_post);
    load_optional_symbol("cg_pub_msgfree", api->pub_msgfree);
    if (!ok) {
        return {};
    }
    return api;
}

[[nodiscard]] CgResult noop_listener_callback(void*, void*, void*, void*) {
    return kCgErrOk;
}

} // namespace

struct Plaza2RuntimeSharedState {
    Plaza2Settings settings;
    std::unique_ptr<RuntimeApi, RuntimeLibraryCloser> api;
};

struct RuntimeFieldPlan {
    std::string name;
    generated::FieldCode field_code{kNoFieldCode};
    generated::ValueClass value_class{generated::ValueClass::kSignedInteger};
    std::string type_token;
    std::size_t offset{0};
    std::size_t size{0};
    std::size_t ordinal{0};
};

struct RuntimeMessagePlan {
    generated::TableCode table_code{kNoTableCode};
    std::size_t msg_index{0};
    std::string msg_name;
    std::vector<RuntimeFieldPlan> fields;
};

template <typename T> [[nodiscard]] T read_unaligned(const void* data) {
    T value{};
    std::memcpy(&value, data, sizeof(T));
    return value;
}

[[nodiscard]] ClearDeletedPayload read_clear_deleted_payload(const void* data) {
    const auto* bytes = static_cast<const std::byte*>(data);
    return {
        .table_idx = read_unaligned<std::uint32_t>(bytes),
        .table_rev = read_unaligned<std::int64_t>(bytes + sizeof(std::uint32_t)),
        .flags = read_unaligned<std::uint32_t>(bytes + sizeof(std::uint32_t) + sizeof(std::int64_t)),
    };
}

[[nodiscard]] std::int64_t read_signed_integer(const void* data, std::size_t size) {
    switch (size) {
    case 1:
        return read_unaligned<std::int8_t>(data);
    case 2:
        return read_unaligned<std::int16_t>(data);
    case 4:
        return read_unaligned<std::int32_t>(data);
    case 8:
        return read_unaligned<std::int64_t>(data);
    default:
        return 0;
    }
}

[[nodiscard]] std::uint64_t read_unsigned_integer(const void* data, std::size_t size) {
    switch (size) {
    case 1:
        return read_unaligned<std::uint8_t>(data);
    case 2:
        return read_unaligned<std::uint16_t>(data);
    case 4:
        return read_unaligned<std::uint32_t>(data);
    case 8:
        return read_unaligned<std::uint64_t>(data);
    default:
        return 0;
    }
}

[[nodiscard]] std::string copy_c_string(const char* data, std::size_t size) {
    if (data == nullptr || size == 0) {
        return {};
    }
    const auto* end = static_cast<const char*>(std::memchr(data, '\0', size));
    const auto count = end == nullptr ? size : static_cast<std::size_t>(end - data);
    return std::string(data, count);
}

[[nodiscard]] std::uint64_t to_unix_seconds(const CgTime& value) {
    std::tm timestamp{};
    timestamp.tm_year = static_cast<int>(value.year) - 1900;
    timestamp.tm_mon = static_cast<int>(value.month) - 1;
    timestamp.tm_mday = static_cast<int>(value.day);
    timestamp.tm_hour = static_cast<int>(value.hour);
    timestamp.tm_min = static_cast<int>(value.minute);
    timestamp.tm_sec = static_cast<int>(value.second);
    // CGate t is Moscow wall time (UTC+03), independent of host timezone.
    const auto seconds = ::timegm(&timestamp) - 3 * 60 * 60;
    return seconds < 0 ? 0 : static_cast<std::uint64_t>(seconds);
}

[[nodiscard]] Plaza2Error convert_runtime_field_to_string(RuntimeApi& api, std::string_view type_token,
                                                          const void* data, std::string& out) {
    if (api.getstr == nullptr) {
        return {
            .code = Plaza2ErrorCode::DecodeFailed,
            .runtime_code = 0,
            .message = "cg_getstr is not available in the loaded CGate runtime",
        };
    }

    std::size_t buffer_size = 64;
    out.assign(buffer_size, '\0');
    auto result = api.getstr(std::string(type_token).c_str(), data, out.data(), &buffer_size);
    if (result == kCgErrBufferTooSmall) {
        out.assign(buffer_size, '\0');
        result = api.getstr(std::string(type_token).c_str(), data, out.data(), &buffer_size);
    }
    if (result != kCgErrOk) {
        auto error = translate_plaza2_result("cg_getstr", result);
        if (!error) {
            error.code = Plaza2ErrorCode::DecodeFailed;
            error.message = "cg_getstr failed while decoding runtime field";
            error.runtime_code = result;
        }
        return error;
    }

    if (buffer_size < out.size()) {
        out.resize(buffer_size);
    }
    while (!out.empty() && out.back() == '\0') {
        out.pop_back();
    }
    return {};
}

[[nodiscard]] const generated::TableDescriptor* find_table_descriptor_for_stream(generated::StreamCode stream_code,
                                                                                 std::string_view table_name) {
    for (const auto& table : generated::TablesForStream(stream_code)) {
        if (table.table_name == table_name) {
            return &table;
        }
    }
    return nullptr;
}

[[nodiscard]] const RuntimeMessagePlan* find_runtime_message_plan(std::span<const RuntimeMessagePlan> plans,
                                                                  std::size_t msg_index, std::string_view msg_name) {
    for (const auto& plan : plans) {
        if (plan.msg_index == msg_index) {
            return &plan;
        }
    }
    (void)msg_name;
    return nullptr;
}

[[nodiscard]] const RuntimeMessagePlan*
find_clear_deleted_runtime_message_plan(std::span<const RuntimeMessagePlan> plans, std::size_t table_idx) {
    return find_runtime_message_plan(plans, table_idx, {});
}

struct Plaza2ListenerCallbackState {
    std::shared_ptr<Plaza2RuntimeSharedState> shared;
    generated::StreamCode stream_code{kNoStreamCode};
    Plaza2ListenerEventHandler* handler{nullptr};
    void* listener_handle{nullptr};
    bool scheme_loaded{false};
    std::span<const Plaza2MessageLayout> expected_layouts;
    std::vector<RuntimeMessagePlan> message_plans;
    std::vector<Plaza2RawTableBinding> raw_tables;
    std::vector<Plaza2DecodedFieldValue> decoded_fields;
    std::vector<std::string> text_storage;
    Plaza2Error last_error;
    std::uint64_t ignored_message_count{0};
};

[[nodiscard]] Plaza2Error ensure_listener_scheme_loaded(Plaza2ListenerCallbackState& state) {
    if (state.scheme_loaded) {
        return {};
    }
    if (state.stream_code == kNoStreamCode && state.expected_layouts.empty()) {
        state.scheme_loaded = true;
        return {};
    }
    if (!state.shared || !state.shared->api || state.shared->api->lsn_getscheme == nullptr ||
        state.listener_handle == nullptr) {
        return {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "listener scheme load requires an active CGate listener handle",
        };
    }

    void* raw_scheme = nullptr;
    const auto scheme_result = state.shared->api->lsn_getscheme(state.listener_handle, &raw_scheme);
    const auto scheme_error = translate_plaza2_result("cg_lsn_getscheme", scheme_result);
    if (scheme_error) {
        return scheme_error;
    }

    const auto* scheme = static_cast<CgSchemeDesc*>(raw_scheme);
    if (!state.expected_layouts.empty()) {
        if (auto error = validate_runtime_message_layouts(scheme, state.expected_layouts); error)
            return error;
        state.scheme_loaded = true;
        return {};
    }
    if (scheme == nullptr || scheme->messages == nullptr) {
        return {
            .code = Plaza2ErrorCode::IncompatibleScheme,
            .runtime_code = 0,
            .message = "INCOMPATIBLE_SCHEME expected=REQUIRED_TABLES got=EMPTY after CG_MSG_OPEN",
        };
    }

    state.message_plans.clear();
    state.raw_tables.clear();
    const bool raw = state.handler && state.handler->wants_raw_replication({});
    std::size_t msg_index = 0;
    for (auto* message = scheme->messages; message != nullptr; message = message->next, ++msg_index) {
        const auto message_name = message->name == nullptr ? std::string{} : std::string(message->name);
        const auto* table = find_table_descriptor_for_stream(state.stream_code, message_name);
        if (table == nullptr && !raw) {
            continue;
        }
        Plaza2RawTableBinding binding{.name = message_name, .index = msg_index, .row_size = message->size};
        for (auto* f = message->fields; f; f = f->next)
            binding.fields.push_back({.name = f->name ? f->name : "",
                                      .type_token = f->type ? f->type : "",
                                      .offset = f->offset,
                                      .size = f->size,
                                      .index = binding.fields.size()});
        state.raw_tables.push_back(std::move(binding));
        RuntimeMessagePlan plan;
        plan.table_code = table ? table->table_code : kNoTableCode;
        plan.msg_index = msg_index;
        plan.msg_name = message_name;

        if (raw) {
            state.message_plans.push_back(std::move(plan));
            continue;
        }
        const auto required_fields = state.handler ? state.handler->replication_fields(table->table_code)
                                                   : generated::FieldsForTable(table->table_code);
        const auto* extended_lot = generated::ExtendedLotVolumeField(table->table_code);
        bool has_extended_lot = false;
        auto* field = message->fields;
        std::size_t ordinal = 0;
        while (field != nullptr) {
            const auto field_name = field->name == nullptr ? std::string_view{} : std::string_view(field->name);
            const generated::FieldDescriptor* descriptor = nullptr;
            for (const auto& candidate : required_fields) {
                if (candidate.field_name == field_name) {
                    descriptor = &candidate;
                    break;
                }
            }
            if (extended_lot && field_name == extended_lot->field_name) {
                if (has_extended_lot || !field->type || extended_lot->type_token != field->type ||
                    field->size != extended_lot->storage_size_bytes || field->offset > message->size ||
                    field->size > message->size - field->offset) {
                    return {.code = Plaza2ErrorCode::IncompatibleScheme,
                            .message = "INCOMPATIBLE_SCHEME " + message_name +
                                       ".xlot_volume expected=one in-bounds d16.8 field"};
                }
                has_extended_lot = true;
                descriptor = extended_lot;
            }
            if (descriptor == nullptr) {
                ++ordinal;
                field = field->next;
                continue;
            }

            // Public trades are emitted as economic events. Validate their
            // named field widths/types before interpreting any native bytes.
            const auto expected_public_size = descriptor->type_token == "d16.5" ? sizeof(public_wire::Bcd16_5)
                                              : descriptor->type_token == "t"   ? sizeof(CgTime)
                                                                                : descriptor->storage_size_bytes;
            if (table->table_code == generated::TableCode::kFortsDealsReplDeal &&
                (!field->type || descriptor->type_token != field->type || expected_public_size != field->size ||
                 field->offset > message->size || field->size > message->size - field->offset)) {
                return {.code = Plaza2ErrorCode::DecodeFailed,
                        .message =
                            "public DEALS schema field type, size or offset mismatch: " + std::string(field_name)};
            }

            plan.fields.push_back({
                .name = std::string(field_name),
                .field_code = descriptor->field_code,
                .value_class = descriptor->value_class,
                .type_token = field->type == nullptr ? std::string{} : std::string(field->type),
                .offset = field->offset,
                .size = field->size,
                .ordinal = ordinal,
            });
            field = field->next;
            ++ordinal;
        }

        if (table->table_code == generated::TableCode::kFortsDealsReplDeal &&
            std::any_of(required_fields.begin(), required_fields.end(), [&](const auto& expected) {
                return std::count_if(plan.fields.begin(), plan.fields.end(),
                                     [&](const auto& item) { return item.field_code == expected.field_code; }) != 1;
            })) {
            return {.code = Plaza2ErrorCode::DecodeFailed,
                    .message = "public DEALS schema does not contain all reviewed deal fields"};
        }
        // Product metadata is the retained decoder's consumed field contract.
        // Validate all of it; unrelated server fields remain accepted above.
        for (const auto& expected : required_fields) {
            const auto actual = std::find_if(plan.fields.begin(), plan.fields.end(),
                                             [&](const auto& f) { return f.field_code == expected.field_code; });
            const bool legacy_lot = extended_lot && expected.field_name == "lot_volume";
            if (actual == plan.fields.end() && legacy_lot && has_extended_lot)
                continue;
            if (actual == plan.fields.end() || actual->type_token != expected.type_token ||
                (legacy_lot && actual->size != expected.storage_size_bytes) || actual->offset > message->size ||
                actual->size > message->size - actual->offset ||
                std::count_if(plan.fields.begin(), plan.fields.end(),
                              [&](const auto& f) { return f.field_code == expected.field_code; }) != 1) {
                return {.code = Plaza2ErrorCode::IncompatibleScheme,
                        .message = "INCOMPATIBLE_SCHEME " + message_name + "." + std::string(expected.field_name) +
                                   " expected=" + std::string(expected.type_token) +
                                   " got=" + (actual == plan.fields.end() ? "MISSING" : actual->type_token)};
            }
        }
        state.message_plans.push_back(std::move(plan));
    }

    if (state.stream_code == generated::StreamCode::kFortsDealsRepl &&
        std::none_of(state.message_plans.begin(), state.message_plans.end(),
                     [](const auto& plan) { return plan.table_code == generated::TableCode::kFortsDealsReplDeal; })) {
        return {.code = Plaza2ErrorCode::DecodeFailed, .message = "public DEALS schema is missing deal table"};
    }
    if (state.message_plans.empty()) {
        return {
            .code = Plaza2ErrorCode::IncompatibleScheme,
            .runtime_code = 0,
            .message = "INCOMPATIBLE_SCHEME expected=REQUIRED_TABLES got=MISSING",
        };
    }

    auto required = required_replication_tables(raw ? kNoStreamCode : state.stream_code);
    while (!required.empty()) {
        const auto comma = required.find(',');
        const auto name = required.substr(0, comma);
        if (std::none_of(state.message_plans.begin(), state.message_plans.end(),
                         [&](const auto& p) { return p.msg_name == name; }))
            return {.code = Plaza2ErrorCode::IncompatibleScheme,
                    .message = "INCOMPATIBLE_SCHEME " + std::string(name) + " expected=TABLE got=MISSING"};
        if (comma == std::string_view::npos)
            break;
        required.remove_prefix(comma + 1);
    }
    state.scheme_loaded = true;
    return {};
}

[[nodiscard]] Plaza2Error dispatch_listener_event(Plaza2ListenerCallbackState& state, Plaza2ListenerEvent event,
                                                  std::size_t native_data_size) {
    event.native_data_size = native_data_size;
    if (state.handler == nullptr) {
        return {};
    }
    if (state.shared->settings.listener_event_log && state.handler->should_log_listener_event(event))
        state.shared->settings.listener_event_log(event);
    const auto error = state.handler->on_plaza2_listener_event(event);
    return error;
}

[[nodiscard]] CgResult listener_callback_bridge(void*, void*, void* raw_msg, void* data) {
    auto* state = static_cast<Plaza2ListenerCallbackState*>(data);
    if (state == nullptr || raw_msg == nullptr) {
        return kCgErrOk;
    }

    struct CallbackTimer {
        const std::function<void(const Plaza2CallbackTiming&)>& report;
        Plaza2CallbackTiming timing;
        std::chrono::steady_clock::time_point started;
        ~CallbackTimer() {
            if (!report)
                return;
            timing.elapsed_ns =
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started)
                    .count();
            try {
                report(timing);
            } catch (...) {
                // Optional diagnostics must not change replication handling.
            }
        }
    } timer{state->shared->settings.listener_callback_timing,
            {.stream_code = state->stream_code, .native_message_type = static_cast<CgMsg*>(raw_msg)->type},
            state->shared->settings.listener_callback_timing ? std::chrono::steady_clock::now()
                                                             : std::chrono::steady_clock::time_point{}};

    auto fail = [&](Plaza2Error error) -> CgResult {
        state->last_error = std::move(error);
        if (state->handler)
            state->handler->on_plaza2_listener_error(state->last_error);
        // Decode errors are recovered by the owning listener supervisor.
        // Never make the CGate connection fail because one projection failed.
        return kCgErrOk;
    };

    try {
        const auto* msg = static_cast<CgMsg*>(raw_msg);
        if (state->last_error && msg->type != kCgMsgOpen && msg->type != kCgMsgClose)
            return kCgErrOk;
        switch (msg->type) {
        case kCgMsgOpen: {
            state->scheme_loaded = false;
            state->last_error = {};
            if (const auto error = ensure_listener_scheme_loaded(*state); error) {
                return fail(error);
            }
            const auto event = Plaza2ListenerEvent{
                .kind = Plaza2ListenerEventKind::Open,
                .stream_code = state->stream_code,
                .text_value = state->stream_code == generated::StreamCode::kFortsRefdataRepl &&
                                      std::none_of(state->message_plans.begin(), state->message_plans.end(),
                                                   [](const auto& plan) {
                                                       return plan.table_code ==
                                                              generated::TableCode::kFortsRefdataReplSysMessages;
                                                   })
                                  ? "REFDATA sys_messages table unavailable; exchange messages cannot be shown"
                                  : "",
                .raw_tables = state->raw_tables,
            };
            if (const auto error = dispatch_listener_event(*state, event, msg->data_size); error) {
                return fail(error);
            }
            return kCgErrOk;
        }
        case kCgMsgClose: {
            if (!state->expected_layouts.empty())
                state->scheme_loaded = false;
            const auto close_reason = msg->data != nullptr && msg->data_size >= sizeof(std::uint32_t)
                                          ? read_unaligned<std::uint32_t>(msg->data)
                                          : 0U;
            const auto event = Plaza2ListenerEvent{
                .kind = Plaza2ListenerEventKind::Close,
                .stream_code = state->stream_code,
                .close_reason = close_reason,
            };
            if (const auto error = dispatch_listener_event(*state, event, msg->data_size); error) {
                return fail(error);
            }
            return kCgErrOk;
        }
        case kCgMsgTnBegin: {
            const auto event = Plaza2ListenerEvent{
                .kind = Plaza2ListenerEventKind::TransactionBegin,
                .stream_code = state->stream_code,
            };
            if (const auto error = dispatch_listener_event(*state, event, msg->data_size); error) {
                return fail(error);
            }
            return kCgErrOk;
        }
        case kCgMsgTnCommit: {
            const auto event = Plaza2ListenerEvent{
                .kind = Plaza2ListenerEventKind::TransactionCommit,
                .stream_code = state->stream_code,
            };
            if (const auto error = dispatch_listener_event(*state, event, msg->data_size); error) {
                return fail(error);
            }
            return kCgErrOk;
        }
        case kCgMsgP2replOnline: {
            const auto event = Plaza2ListenerEvent{
                .kind = Plaza2ListenerEventKind::Online,
                .stream_code = state->stream_code,
            };
            if (const auto error = dispatch_listener_event(*state, event, msg->data_size); error) {
                return fail(error);
            }
            return kCgErrOk;
        }
        case kCgMsgP2replLifenum: {
            std::uint64_t life_number = 0;
            if (msg->data != nullptr && msg->data_size >= sizeof(CgDataLifeNum)) {
                life_number = static_cast<std::uint64_t>(static_cast<const CgDataLifeNum*>(msg->data)->life_number);
            } else if (msg->data != nullptr && msg->data_size >= sizeof(std::uint32_t)) {
                life_number = read_unaligned<std::uint32_t>(msg->data);
            }
            const auto event = Plaza2ListenerEvent{
                .kind = Plaza2ListenerEventKind::LifeNum,
                .stream_code = state->stream_code,
                .unsigned_value = life_number,
            };
            if (const auto error = dispatch_listener_event(*state, event, msg->data_size); error) {
                return fail(error);
            }
            return kCgErrOk;
        }
        case kCgMsgP2replClearDeleted: {
            constexpr auto kPackedClearDeletedSize =
                sizeof(std::uint32_t) + sizeof(std::int64_t) + sizeof(std::uint32_t);
            if (msg->data == nullptr || msg->data_size < kPackedClearDeletedSize) {
                return fail({
                    .code = Plaza2ErrorCode::DecodeFailed,
                    .runtime_code = 0,
                    .message = "CG_MSG_P2REPL_CLEARDELETED did not provide cg_data_cleardeleted_t payload",
                });
            }
            const auto payload = read_clear_deleted_payload(msg->data);
            const auto* plan = find_clear_deleted_runtime_message_plan(state->message_plans, payload.table_idx);
            if (plan)
                timer.timing.table_code = plan->table_code;
            if (!plan) {
                ++state->ignored_message_count;
                return kCgErrOk;
            }
            const auto event = Plaza2ListenerEvent{
                .kind = Plaza2ListenerEventKind::ClearDeleted,
                .stream_code = state->stream_code,
                .table_code = plan == nullptr ? kNoTableCode : plan->table_code,
                .signed_value = payload.table_rev,
                .clear_deleted_flags = payload.flags,
                .table_index = payload.table_idx,
                .raw_table = &state->raw_tables[static_cast<std::size_t>(plan - state->message_plans.data())],
            };
            if (const auto error = dispatch_listener_event(*state, event, msg->data_size); error) {
                return fail(error);
            }
            return kCgErrOk;
        }
        case kCgMsgP2replReplState: {
            const auto text =
                msg->data == nullptr ? std::string_view{} : std::string_view(static_cast<const char*>(msg->data));
            const auto event = Plaza2ListenerEvent{
                .kind = Plaza2ListenerEventKind::ReplState,
                .stream_code = state->stream_code,
                .text_value = text,
            };
            if (const auto error = dispatch_listener_event(*state, event, msg->data_size); error) {
                return fail(error);
            }
            return kCgErrOk;
        }
        case kCgMsgData: {
            if (state->stream_code != kNoStreamCode) {
                return fail({
                    .code = Plaza2ErrorCode::DecodeFailed,
                    .runtime_code = 0,
                    .message = "CG_MSG_DATA is only valid on an untyped CGate reply listener",
                });
            }
            const auto* payload = static_cast<const CgMsgData*>(raw_msg);
            const auto raw_payload =
                payload->data == nullptr
                    ? std::span<const std::byte>{}
                    : std::span<const std::byte>{static_cast<const std::byte*>(payload->data), payload->data_size};
            if (!state->expected_layouts.empty()) {
                if (!state->scheme_loaded)
                    return fail(incompatible_message_layout("reply", "reply arrived before layout validation"));
                const auto expected =
                    std::ranges::find(state->expected_layouts, payload->msg_id, &Plaza2MessageLayout::id);
                if (expected != state->expected_layouts.end() && raw_payload.size() != expected->size)
                    return fail(incompatible_message_layout(expected->name, "reply payload size mismatch"));
            }
            const auto event = Plaza2ListenerEvent{
                .kind = Plaza2ListenerEventKind::StreamData,
                .stream_code = kNoStreamCode,
                .message_id = static_cast<std::int32_t>(payload->msg_id),
                .message_name = payload->msg_name == nullptr ? std::string_view{} : std::string_view(payload->msg_name),
                .user_id = payload->user_id,
                .raw_payload = raw_payload,
            };
            if (const auto error = dispatch_listener_event(*state, event, msg->data_size); error) {
                return fail(error);
            }
            return kCgErrOk;
        }
        case kCgMsgP2MqTimeout: {
            if (state->stream_code != kNoStreamCode) {
                return fail({
                    .code = Plaza2ErrorCode::DecodeFailed,
                    .runtime_code = 0,
                    .message = "CG_MSG_P2MQ_TIMEOUT is only valid on an untyped CGate reply listener",
                });
            }
            // Reviewed MOEX CGate 9.3/9.9 cgate.h: timeout uses cg_msg_data_t;
            // only the originating uint32 user_id is contractually meaningful.
            const auto* payload = static_cast<const CgMsgData*>(raw_msg);
            const auto event = Plaza2ListenerEvent{
                .kind = Plaza2ListenerEventKind::Timeout,
                .stream_code = kNoStreamCode,
                .user_id = payload->user_id,
            };
            if (const auto error = dispatch_listener_event(*state, event, msg->data_size); error) {
                return fail(error);
            }
            return kCgErrOk;
        }
        case kCgMsgStreamData: {
            const auto* payload = static_cast<const CgMsgStreamData*>(raw_msg);
            const auto* plan = find_runtime_message_plan(
                state->message_plans, payload->msg_index,
                payload->msg_name == nullptr ? std::string_view{} : std::string_view(payload->msg_name));
            if (plan)
                timer.timing.table_code = plan->table_code;
            if (plan == nullptr) {
                ++state->ignored_message_count;
                return kCgErrOk;
            }

            if (state->handler && state->handler->wants_raw_replication(plan->msg_name)) {
                // No per-record strings, heap allocation, timestamp rounding or decimal formatting.
                if (plan->msg_index != payload->msg_index || !payload->data ||
                    (payload->num_nulls && !payload->nulls)) {
                    return fail({.code = Plaza2ErrorCode::DecodeFailed,
                                 .message = "invalid public raw record index or buffer"});
                }
                const auto event = Plaza2ListenerEvent{
                    .kind = Plaza2ListenerEventKind::StreamData,
                    .stream_code = state->stream_code,
                    .table_code = plan->table_code,
                    .message_name = plan->msg_name,
                    .raw_payload = {static_cast<const std::byte*>(payload->data), payload->data_size},
                    .signed_value = payload->rev,
                    .raw_nulls = {payload->nulls, payload->num_nulls},
                    .table_index = payload->msg_index,
                    .raw_table = &state->raw_tables[static_cast<std::size_t>(plan - state->message_plans.data())],
                };
                if (const auto error = dispatch_listener_event(*state, event, msg->data_size); error)
                    return fail(error);
                return kCgErrOk;
            }

            state->decoded_fields.clear();
            state->text_storage.clear();
            state->decoded_fields.reserve(plan->fields.size());
            state->text_storage.reserve(plan->fields.size());

            for (const auto& field : plan->fields) {
                if (payload->data == nullptr || payload->data_size < field.offset + field.size) {
                    return fail({
                        .code = Plaza2ErrorCode::DecodeFailed,
                        .runtime_code = 0,
                        .message = "CG_MSG_STREAM_DATA payload size is smaller than the runtime field plan",
                    });
                }
                if (payload->nulls != nullptr && field.ordinal < payload->num_nulls &&
                    payload->nulls[field.ordinal] != 0U) {
                    continue;
                }

                const auto* field_ptr = static_cast<const std::byte*>(payload->data) + field.offset;
                Plaza2DecodedFieldValue decoded{
                    .field_code = field.field_code,
                    .raw_value = {field_ptr, field.size},
                    .type_token = field.type_token,
                };

                switch (field.value_class) {
                case generated::ValueClass::kSignedInteger:
                    decoded.kind = Plaza2DecodedValueKind::SignedInteger;
                    decoded.signed_value = read_signed_integer(field_ptr, field.size);
                    break;
                case generated::ValueClass::kUnsignedInteger:
                    decoded.kind = Plaza2DecodedValueKind::UnsignedInteger;
                    decoded.unsigned_value = read_unsigned_integer(field_ptr, field.size);
                    break;
                case generated::ValueClass::kFixedString:
                    decoded.kind = Plaza2DecodedValueKind::String;
                    state->text_storage.push_back(text::spectra_fixed_string_to_utf8(
                        {reinterpret_cast<const char*>(field_ptr), field.type_token == "a" ? 1 : field.size}));
                    decoded.text_value = state->text_storage.back();
                    break;
                case generated::ValueClass::kDecimal:
                    decoded.kind = Plaza2DecodedValueKind::Decimal;
                    if (field.type_token == "d16.5" && field.size == sizeof(public_wire::Bcd16_5)) {
                        const auto exact = public_wire::decimal_value(
                            public_wire::load<public_wire::Bcd16_5>({field_ptr, field.size}));
                        if (exact.has_value()) {
                            decoded.decimal_mantissa = exact->mantissa;
                            decoded.decimal_scale = exact->scale;
                            decoded.decimal_exact = true;
                        }
                    }
                    state->text_storage.emplace_back();
                    if (const auto error = convert_runtime_field_to_string(*state->shared->api, field.type_token,
                                                                           field_ptr, state->text_storage.back());
                        error) {
                        if (field.name != "xlot_volume")
                            return fail(error);
                        // Retain an invalid value so the projector fences only this instrument.
                        state->text_storage.back().clear();
                    }
                    decoded.text_value = state->text_storage.back();
                    break;
                case generated::ValueClass::kFloatingPoint:
                    decoded.kind = Plaza2DecodedValueKind::FloatingPoint;
                    state->text_storage.emplace_back();
                    if (const auto error = convert_runtime_field_to_string(*state->shared->api, field.type_token,
                                                                           field_ptr, state->text_storage.back());
                        error) {
                        return fail(error);
                    }
                    decoded.text_value = state->text_storage.back();
                    break;
                case generated::ValueClass::kTimestamp: {
                    decoded.kind = Plaza2DecodedValueKind::Timestamp;
                    const auto time_value = read_unaligned<CgTime>(field_ptr);
                    decoded.unsigned_value = to_unix_seconds(time_value);
                    decoded.timestamp_ns = decoded.unsigned_value * 1000000000ULL + time_value.msec * 1000000ULL;
                    break;
                }
                case generated::ValueClass::kBinary:
                    continue;
                }

                state->decoded_fields.push_back(decoded);
            }

            const auto event = Plaza2ListenerEvent{
                .kind = Plaza2ListenerEventKind::StreamData,
                .stream_code = state->stream_code,
                .table_code = plan->table_code,
                .fields = state->decoded_fields,
                .message_name = plan->msg_name,
                .raw_payload = {static_cast<const std::byte*>(payload->data), payload->data_size},
                .signed_value = payload->rev,
                .raw_nulls = {payload->nulls, payload->num_nulls},
                .table_index = payload->msg_index,
                .raw_table = &state->raw_tables[static_cast<std::size_t>(plan - state->message_plans.data())],
            };
            if (const auto error = dispatch_listener_event(*state, event, msg->data_size); error) {
                return fail(error);
            }
            return kCgErrOk;
        }
        default:
            if (state->handler && state->handler->wants_raw_replication({})) {
                return fail(
                    {.code = Plaza2ErrorCode::DecodeFailed, .message = "unsupported public replication callback"});
            }
            return kCgErrOk;
        }
    } catch (const std::exception& error) {
        return fail({
            .code = Plaza2ErrorCode::CallbackFailed,
            .runtime_code = 0,
            .message = std::string("PLAZA II listener callback failed: ") + error.what(),
        });
    } catch (...) {
        return fail({
            .code = Plaza2ErrorCode::CallbackFailed,
            .runtime_code = 0,
            .message = "PLAZA II listener callback failed with an unknown exception",
        });
    }
}

Plaza2Error validate_plaza2_settings(const Plaza2Settings& settings) {
    if (settings.runtime_root.empty()) {
        return {
            .code = Plaza2ErrorCode::InvalidConfiguration,
            .runtime_code = 0,
            .message = "runtime_root must be set for PLAZA II runtime probing",
        };
    }
    return {};
}

std::string_view plaza2_compatibility_name(Plaza2Compatibility compatibility) noexcept {
    switch (compatibility) {
    case Plaza2Compatibility::Unknown:
        return "Unknown";
    case Plaza2Compatibility::Compatible:
        return "Compatible";
    case Plaza2Compatibility::CompatibleWithWarnings:
        return "CompatibleWithWarnings";
    case Plaza2Compatibility::Incompatible:
        return "Incompatible";
    }
    return "Unknown";
}

std::string make_plaza2_application_name(std::string_view prefix, std::string_view scope, std::uint32_t instance) {
    std::string sanitized_prefix = sanitize_token(prefix);
    std::string sanitized_scope = sanitize_token(scope);
    if (sanitized_prefix.empty()) {
        sanitized_prefix = "connectors";
    }
    if (sanitized_scope.empty()) {
        sanitized_scope = "plaza2";
    }
    std::ostringstream name;
    name << sanitized_prefix << '_' << sanitized_scope << '_' << instance;
    auto result = name.str();
    if (result.size() > 64) {
        result.resize(64);
    }
    return result;
}

Plaza2Error translate_plaza2_result(std::string_view operation, std::uint32_t runtime_code) {
    if (runtime_code == kCgErrOk || (operation == "cg_conn_process" && runtime_code == kCgErrTimeout)) {
        return {};
    }

    Plaza2Error error;
    error.runtime_code = runtime_code;
    error.code = Plaza2ErrorCode::UnknownRuntimeResult;

    switch (runtime_code) {
    case kCgErrInvalidArgument:
        error.code = Plaza2ErrorCode::InvalidConfiguration;
        error.message = std::string(operation) + ": CG_ERR_INVALIDARGUMENT";
        break;
    case kCgErrIncorrectState:
        error.code = Plaza2ErrorCode::AdapterState;
        error.message = std::string(operation) + ": CG_ERR_INCORRECTSTATE";
        break;
    case kCgErrInternal:
        error.code = Plaza2ErrorCode::RuntimeCallFailed;
        error.message = std::string(operation) + ": CG_ERR_INTERNAL";
        break;
    case kCgErrUnsupported:
        error.code = Plaza2ErrorCode::RuntimeCallFailed;
        error.message = std::string(operation) + ": CG_ERR_UNSUPPORTED";
        break;
    case kCgErrMore:
        error.code = Plaza2ErrorCode::RuntimeCallFailed;
        error.message = std::string(operation) + ": CG_ERR_MORE";
        break;
    case kCgErrTimeout:
        error.code = Plaza2ErrorCode::RuntimeCallFailed;
        error.message = std::string(operation) + ": CG_ERR_TIMEOUT";
        break;
    case kCgErrServiceUnavailable:
        error.code = Plaza2ErrorCode::AdapterState;
        error.message = std::string(operation) + ": p2err 36866=0x9002 SERV:NO_SERVICE";
        break;
    default:
        error.message = std::string(operation) + ": CGate returned runtime code " + std::to_string(runtime_code);
        break;
    }
    return error;
}

Plaza2RuntimeProbeReport Plaza2RuntimeProbe::probe(const Plaza2Settings& settings) {
    Plaza2RuntimeProbeReport report;
    report.layout.runtime_root = settings.runtime_root;
    report.layout.expected_config_files = expected_config_files_for_settings(settings);

    const auto validation_error = validate_plaza2_settings(settings);
    if (validation_error) {
        push_issue(report.issues, Plaza2ProbeIssueCode::UnsupportedLayout, true, "settings", validation_error.message);
        report.compatibility = Plaza2Compatibility::Incompatible;
        return report;
    }

    report.runtime_root_present = std::filesystem::exists(settings.runtime_root);
    if (!report.runtime_root_present) {
        push_issue(report.issues, Plaza2ProbeIssueCode::MissingRuntimeRoot, true, settings.runtime_root.string(),
                   "runtime root does not exist");
        report.compatibility = Plaza2Compatibility::Incompatible;
        return report;
    }

    const auto library_path = resolve_library_path(settings);
    if (!library_path.has_value()) {
        push_issue(report.issues, Plaza2ProbeIssueCode::MissingLibrary, true, settings.runtime_root.string(),
                   "CGate runtime library was not found under runtime_root/bin, runtime_root/lib, or runtime_root");
    } else {
        report.layout.library_path = *library_path;
        report.runtime_library_present = std::filesystem::exists(*library_path);
        if (report.runtime_library_present) {
            report.runtime_library_sha256 = detail::sha256_file(*library_path);
            if (!settings.expected_runtime_library_sha256.empty() &&
                report.runtime_library_sha256 != settings.expected_runtime_library_sha256) {
                push_issue(report.issues, Plaza2ProbeIssueCode::FileHashMismatch, false,
                           library_path->filename().string(),
                           "runtime library hash mismatch: expected " + settings.expected_runtime_library_sha256 +
                               ", got " + report.runtime_library_sha256);
            }
        }
        auto library_issues = std::vector<Plaza2ProbeIssue>{};
        auto resolved_symbols = std::vector<std::string>{};
        auto api = load_runtime_api(*library_path, &resolved_symbols, &library_issues);
        report.runtime_library_loadable = api != nullptr;
        report.fake_runtime_marker_present =
            api != nullptr && ::dlsym(api->library_handle, "moex_fake_cgate_runtime_v1") != nullptr;
        report.resolved_symbols = std::move(resolved_symbols);
        for (const auto required_symbol : kRequiredTradingSymbols) {
            if (std::ranges::find(report.resolved_symbols, required_symbol) == report.resolved_symbols.end()) {
                report.missing_trading_symbols.emplace_back(required_symbol);
            }
        }
        report.trading_capable = report.runtime_library_loadable && report.missing_trading_symbols.empty();
        report.issues.insert(report.issues.end(), library_issues.begin(), library_issues.end());
    }

    const auto scheme_dir = resolve_scheme_dir(settings);
    if (!scheme_dir.has_value()) {
        push_issue(report.issues, Plaza2ProbeIssueCode::MissingSchemeDirectory, true, settings.runtime_root.string(),
                   "scheme directory was not found under runtime_root/scheme, runtime_root/Scheme, runtime_root/ini, "
                   "or runtime_root");
    } else {
        report.layout.scheme_dir = *scheme_dir;
        report.layout.scheme_path = *scheme_dir / kSchemeFilename;
        report.scheme_file_present = std::filesystem::exists(report.layout.scheme_path);
        if (!report.scheme_file_present) {
            push_issue(report.issues, Plaza2ProbeIssueCode::MissingSchemeFile, true, report.layout.scheme_path.string(),
                       "expected runtime scheme file is missing");
        } else {
            report.runtime_scheme_sha256 = detail::sha256_file(report.layout.scheme_path);
            if (!settings.expected_scheme_sha256.empty() &&
                report.runtime_scheme_sha256 != settings.expected_scheme_sha256)
                push_issue(report.issues, Plaza2ProbeIssueCode::FileHashMismatch, false, "scheme",
                           "runtime scheme hash differs from configured diagnostic identity");
            for (const auto& raw : read_file_lines(report.layout.scheme_path)) {
                const auto line = trim_copy(raw);
                for (const auto& marker :
                     {std::pair{"; Spectra release:", &report.layout.version_markers.spectra_release},
                      std::pair{"; DDS version:", &report.layout.version_markers.dds_version},
                      std::pair{"; Target polygon:", &report.layout.version_markers.target_polygon},
                      std::pair{"; Target poligon:", &report.layout.version_markers.target_polygon}})
                    if (line.starts_with(marker.first))
                        *marker.second = trim_copy(std::string_view(line).substr(std::strlen(marker.first)));
            }
            if (!settings.expected_spectra_release.empty() &&
                report.layout.version_markers.spectra_release != settings.expected_spectra_release)
                push_issue(report.issues, Plaza2ProbeIssueCode::UnsupportedVersion, false, "scheme",
                           "runtime release differs from configured diagnostic identity");
        }
    }

    if (report.fake_runtime_marker_present) {
        report.runtime_identity_recognized = true;
        report.runtime_version = "fake-runtime-v1";
    } else if (report.runtime_library_loadable && report.scheme_file_present) {
        report.runtime_identity_recognized = true;
        report.runtime_version = report.layout.version_markers.spectra_release;
    }

    const auto config_dir = resolve_config_dir(settings);
    if (!config_dir.has_value()) {
        push_issue(report.issues, Plaza2ProbeIssueCode::MissingConfigDirectory, true, settings.runtime_root.string(),
                   "config directory was not found under runtime_root/config, runtime_root/cfg, runtime_root/ini, or "
                   "runtime_root");
    } else {
        report.layout.config_dir = *config_dir;
        report.config_dir_present = true;
        report.layout.present_config_files = collect_present_config_files(*config_dir);
        const std::set<std::string> expected(report.layout.expected_config_files.begin(),
                                             report.layout.expected_config_files.end());
        const std::set<std::string> present(report.layout.present_config_files.begin(),
                                            report.layout.present_config_files.end());
        for (const auto& expected_name : expected) {
            const auto expected_path =
                env_open_ini_path(settings.env_open_settings).has_value()
                    ? resolve_config_ini_path(*config_dir, *env_open_ini_path(settings.env_open_settings))
                    : *config_dir / expected_name;
            if (!std::filesystem::exists(expected_path)) {
                push_issue(report.issues, Plaza2ProbeIssueCode::MissingConfigFile, true, expected_name,
                           "expected config file is missing from resolved config directory");
            }
        }
        for (const auto& present_name : present) {
            if (!expected.contains(present_name)) {
                push_issue(report.issues, Plaza2ProbeIssueCode::UnexpectedConfigFile, false, present_name,
                           "unexpected config file is present in resolved config directory");
            }
        }
    }

    report.compatibility = compatibility_from_issues(report.issues);
    return report;
}

std::span<const std::string_view> Plaza2RuntimeProbe::expected_config_filenames(Plaza2Environment environment) {
    if (environment == Plaza2Environment::Prod) {
        return kProdConfigFiles;
    }
    return kTestConfigFiles;
}

std::span<const std::string_view> Plaza2RuntimeProbe::required_runtime_symbols() {
    return kRequiredSymbols;
}

std::span<const std::string_view> Plaza2RuntimeProbe::required_trading_symbols() {
    return kRequiredTradingSymbols;
}

Plaza2Env::~Plaza2Env() {
    if (open_) {
        static_cast<void>(close());
    }
}

Plaza2Error Plaza2Env::open(const Plaza2Settings& settings) {
    if (open_) {
        return {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "cg_env_open called while PLAZA II environment is already open",
        };
    }
    if (settings.env_open_settings.empty()) {
        return {
            .code = Plaza2ErrorCode::InvalidConfiguration,
            .runtime_code = 0,
            .message = "env_open_settings must be set explicitly for Phase 3C adapter open",
        };
    }

    const auto library_path = resolve_library_path(settings);
    if (!library_path.has_value()) {
        return {
            .code = Plaza2ErrorCode::MissingRuntime,
            .runtime_code = 0,
            .message = "CGate runtime library could not be resolved from Plaza2Settings",
        };
    }

    auto state = std::make_shared<Plaza2RuntimeSharedState>();
    state->settings = settings;
    std::vector<Plaza2ProbeIssue> ignored_issues;
    state->api = load_runtime_api(*library_path, nullptr, &ignored_issues);
    if (!state->api) {
        return {
            .code = Plaza2ErrorCode::SymbolLoadFailed,
            .runtime_code = 0,
            .message = ignored_issues.empty() ? "failed to load CGate runtime library" : ignored_issues.front().message,
        };
    }

    const auto result = state->api->env_open(settings.env_open_settings.c_str());
    const auto translated = translate_plaza2_result("cg_env_open", result);
    if (translated) {
        return translated;
    }

    shared_ = std::move(state);
    open_ = true;
    return {};
}

Plaza2Error Plaza2Env::close() {
    if (!open_ || !shared_ || !shared_->api) {
        return {};
    }
    const auto result = shared_->api->env_close();
    const auto translated = translate_plaza2_result("cg_env_close", result);
    if (!translated) {
        open_ = false;
        shared_.reset();
    }
    return translated;
}

bool Plaza2Env::is_open() const noexcept {
    return open_;
}

Plaza2Connection::~Plaza2Connection() {
    if (handle_ != nullptr) {
        static_cast<void>(destroy());
    }
}

Plaza2Error Plaza2Connection::create(Plaza2Env& env, std::string_view settings) {
    if (!env.open_ || !env.shared_ || !env.shared_->api) {
        return {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "connection create requires an open PLAZA II environment",
        };
    }
    if (handle_ != nullptr) {
        return {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "connection is already created",
        };
    }
    if (settings.empty()) {
        return {
            .code = Plaza2ErrorCode::InvalidConfiguration,
            .runtime_code = 0,
            .message = "connection settings must be provided explicitly in Phase 3C",
        };
    }

    shared_ = env.shared_;
    void* raw_handle = nullptr;
    const auto result = shared_->api->conn_new(std::string(settings).c_str(), &raw_handle);
    const auto translated = translate_plaza2_result("cg_conn_new", result);
    if (translated) {
        shared_.reset();
        return translated;
    }
    handle_ = raw_handle;
    return {};
}

Plaza2Error Plaza2Connection::open(std::string_view settings) {
    if (!shared_ || !shared_->api || handle_ == nullptr) {
        return {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "connection open requires a created connection",
        };
    }
    const std::string copied_settings(settings);
    const auto result = shared_->api->conn_open(handle_, copied_settings.empty() ? nullptr : copied_settings.c_str());
    return translate_plaza2_result("cg_conn_open", result);
}

Plaza2Error Plaza2Connection::process(std::uint32_t timeout_ms, std::uint32_t* runtime_code) {
    if (!shared_ || !shared_->api || handle_ == nullptr) {
        return {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "connection process requires a created connection",
        };
    }
    const auto result = shared_->api->conn_process(handle_, timeout_ms, nullptr);
    if (runtime_code != nullptr) {
        *runtime_code = result;
    }
    // Poll timeout is a successful no-event iteration, not a failed runtime call.
    if (result == kCgErrOk || result == kCgErrTimeout)
        return {};
    return translate_plaza2_result("cg_conn_process", result);
}

Plaza2Error Plaza2Connection::close() {
    if (!shared_ || !shared_->api || handle_ == nullptr) {
        return {};
    }
    return translate_plaza2_result("cg_conn_close", shared_->api->conn_close(handle_));
}

Plaza2Error Plaza2Connection::destroy() {
    if (!shared_ || !shared_->api || handle_ == nullptr) {
        return {};
    }
    const auto result = shared_->api->conn_destroy(handle_);
    const auto translated = translate_plaza2_result("cg_conn_destroy", result);
    if (!translated) {
        handle_ = nullptr;
        shared_.reset();
    }
    return translated;
}

Plaza2Error Plaza2Connection::state(std::uint32_t& out_state) const {
    if (!shared_ || !shared_->api || handle_ == nullptr) {
        return {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "connection state requires a created connection",
        };
    }
    return translate_plaza2_result("cg_conn_getstate", shared_->api->conn_getstate(handle_, &out_state));
}

bool Plaza2Connection::is_created() const noexcept {
    return handle_ != nullptr;
}

const Plaza2Error& Plaza2Listener::last_callback_error() const noexcept {
    static const Plaza2Error none;
    return callback_state_ ? callback_state_->last_error : none;
}

Plaza2Listener::Plaza2Listener() = default;

Plaza2Listener::~Plaza2Listener() {
    if (handle_ != nullptr) {
        static_cast<void>(destroy());
    }
}

Plaza2Listener::Plaza2Listener(Plaza2Listener&&) noexcept = default;

Plaza2Listener& Plaza2Listener::operator=(Plaza2Listener&&) noexcept = default;

Plaza2Error Plaza2Listener::create(Plaza2Connection& connection, std::string_view settings) {
    return create(connection, kNoStreamCode, settings, nullptr);
}

Plaza2Error Plaza2Listener::create(Plaza2Connection& connection, generated::StreamCode stream_code,
                                   std::string_view settings, Plaza2ListenerEventHandler* handler,
                                   std::span<const Plaza2MessageLayout> layouts) {
    if (!connection.shared_ || !connection.shared_->api || connection.handle_ == nullptr) {
        return {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "listener create requires a created connection",
        };
    }
    if (handle_ != nullptr) {
        return {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "listener is already created",
        };
    }
    if (settings.empty()) {
        return {
            .code = Plaza2ErrorCode::InvalidConfiguration,
            .runtime_code = 0,
            .message = "listener settings must be provided explicitly in Phase 3C",
        };
    }
    if (!layouts.empty() && (stream_code != kNoStreamCode || !handler))
        return {.code = Plaza2ErrorCode::InvalidConfiguration,
                .message = "reply layout validation requires an untyped listener with a callback"};

    shared_ = connection.shared_;
    callback_state_.reset();
    if (handler != nullptr) {
        callback_state_ = std::make_unique<Plaza2ListenerCallbackState>();
        callback_state_->shared = shared_;
        callback_state_->stream_code = stream_code;
        callback_state_->handler = handler;
        callback_state_->expected_layouts = layouts;
    }

    void* raw_handle = nullptr;
    const std::string copied_settings(settings);
    const auto result =
        shared_->api->lsn_new(connection.handle_, copied_settings.c_str(),
                              handler == nullptr ? &noop_listener_callback : &listener_callback_bridge,
                              callback_state_ == nullptr ? nullptr : callback_state_.get(), &raw_handle);
    const auto translated = translate_plaza2_result("cg_lsn_new", result);
    if (translated) {
        callback_state_.reset();
        shared_.reset();
        return translated;
    }
    handle_ = raw_handle;
    if (callback_state_ != nullptr) {
        callback_state_->listener_handle = raw_handle;
    }
    return {};
}

void Plaza2Listener::clear_callback_error() noexcept {
    if (callback_state_)
        callback_state_->last_error = {};
}

Plaza2Error Plaza2Listener::open(std::string_view settings) {
    if (!shared_ || !shared_->api || handle_ == nullptr) {
        return {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "listener open requires a created listener",
        };
    }
    if (callback_state_ && !callback_state_->expected_layouts.empty())
        callback_state_->scheme_loaded = false;
    const std::string copied_settings(settings);
    return translate_plaza2_result(
        "cg_lsn_open", shared_->api->lsn_open(handle_, copied_settings.empty() ? nullptr : copied_settings.c_str()));
}

Plaza2Error Plaza2Listener::close() {
    if (callback_state_ && !callback_state_->expected_layouts.empty())
        callback_state_->scheme_loaded = false;
    if (!shared_ || !shared_->api || handle_ == nullptr) {
        return {};
    }
    return translate_plaza2_result("cg_lsn_close", shared_->api->lsn_close(handle_));
}

Plaza2Error Plaza2Listener::destroy() {
    if (!shared_ || !shared_->api || handle_ == nullptr) {
        return {};
    }
    const auto result = shared_->api->lsn_destroy(handle_);
    const auto translated = translate_plaza2_result("cg_lsn_destroy", result);
    if (!translated) {
        handle_ = nullptr;
        callback_state_.reset();
        shared_.reset();
    }
    return translated;
}

Plaza2Error Plaza2Listener::state(std::uint32_t& out_state) const {
    if (!shared_ || !shared_->api || handle_ == nullptr) {
        return {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "listener state requires a created listener",
        };
    }
    return translate_plaza2_result("cg_lsn_getstate", shared_->api->lsn_getstate(handle_, &out_state));
}

bool Plaza2Listener::is_created() const noexcept {
    return handle_ != nullptr;
}

bool Plaza2Listener::message_layouts_validated() const noexcept {
    return callback_state_ && !callback_state_->expected_layouts.empty() && callback_state_->scheme_loaded &&
           !callback_state_->last_error;
}

Plaza2Publisher::~Plaza2Publisher() {
    if (handle_ != nullptr) {
        static_cast<void>(destroy());
    }
}

Plaza2Error Plaza2Publisher::create(Plaza2Connection& connection, std::string_view settings) {
    if (!connection.shared_ || !connection.shared_->api || connection.handle_ == nullptr) {
        return {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "publisher create requires a created PLAZA II connection",
        };
    }
    if (connection.shared_->api->pub_new == nullptr) {
        return {
            .code = Plaza2ErrorCode::SymbolLoadFailed,
            .message = "loaded CGate runtime does not expose cg_pub_new",
        };
    }
    if (handle_ != nullptr) {
        return {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "publisher is already created",
        };
    }
    if (settings.empty()) {
        return {
            .code = Plaza2ErrorCode::InvalidConfiguration,
            .message = "publisher settings must be provided explicitly",
        };
    }

    shared_ = connection.shared_;
    void* raw_handle = nullptr;
    const std::string copied_settings(settings);
    const auto result = shared_->api->pub_new(connection.handle_, copied_settings.c_str(), &raw_handle);
    const auto translated = translate_plaza2_result("cg_pub_new", result);
    if (translated) {
        shared_.reset();
        return translated;
    }
    handle_ = raw_handle;
    return {};
}

Plaza2Error Plaza2Publisher::open(std::string_view settings) {
    if (!shared_ || !shared_->api || handle_ == nullptr) {
        return {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "publisher open requires a created publisher",
        };
    }
    if (shared_->api->pub_open == nullptr) {
        return {
            .code = Plaza2ErrorCode::SymbolLoadFailed,
            .message = "loaded CGate runtime does not expose cg_pub_open",
        };
    }
    const std::string copied_settings(settings);
    return translate_plaza2_result(
        "cg_pub_open", shared_->api->pub_open(handle_, copied_settings.empty() ? nullptr : copied_settings.c_str()));
}

Plaza2Error Plaza2Publisher::validate_message_layouts(std::span<const Plaza2MessageLayout> layouts) const {
    std::uint32_t current_state{};
    if (auto error = state(current_state); error)
        return error;
    if (current_state != kCgStateActive || layouts.empty())
        return {.code = Plaza2ErrorCode::AdapterState,
                .message = "publisher layout validation requires an active publisher and a layout contract"};
    if (!shared_->api->pub_getscheme)
        return {.code = Plaza2ErrorCode::SymbolLoadFailed,
                .message = "loaded CGate runtime does not expose cg_pub_getscheme"};

    void* scheme = nullptr;
    if (auto error = translate_plaza2_result("cg_pub_getscheme", shared_->api->pub_getscheme(handle_, &scheme)); error)
        return error;
    return validate_runtime_message_layouts(static_cast<const CgSchemeDesc*>(scheme), layouts);
}

Plaza2Error Plaza2Publisher::prewarm_by_message_name(std::string_view message_name) {
    if (!shared_ || !shared_->api || handle_ == nullptr || message_name.empty())
        return {.code = Plaza2ErrorCode::AdapterState,
                .message = "publisher prewarm requires a created publisher/name"};
    if (!shared_->api->pub_msgnew || !shared_->api->pub_msgfree)
        return {.code = Plaza2ErrorCode::SymbolLoadFailed,
                .message = "publisher prewarm requires allocation/free symbols"};
    const std::string copied_name(message_name);
    void* message = nullptr;
    ++call_counts_.msgnew;
    const auto allocated = shared_->api->pub_msgnew(handle_, kCgKeyName, copied_name.c_str(), &message);
    if (const auto error = translate_plaza2_result("cg_pub_msgnew", allocated); error)
        return error;
    return translate_plaza2_result("cg_pub_msgfree", shared_->api->pub_msgfree(handle_, message));
}

Plaza2PublisherMessageResult Plaza2Publisher::post_by_message_name(std::string_view message_name,
                                                                   std::span<const std::byte> payload,
                                                                   std::uint32_t user_id, bool need_reply,
                                                                   bool measure_timing, bool measure_stages,
                                                                   std::int64_t until_utc_ms) {
    const auto prepare_started =
        measure_stages ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    Plaza2PublisherMessageResult outcome;
    if (!shared_ || !shared_->api || handle_ == nullptr) {
        outcome.validation_error = {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "publisher post requires a created publisher",
        };
        return outcome;
    }
    if (shared_->api->pub_msgnew == nullptr || shared_->api->pub_post == nullptr ||
        shared_->api->pub_msgfree == nullptr) {
        outcome.validation_error = {
            .code = Plaza2ErrorCode::SymbolLoadFailed,
            .message = "loaded CGate runtime does not expose all publisher message symbols",
        };
        return outcome;
    }
    if (message_name.empty() || payload.empty()) {
        outcome.validation_error = {
            .code = Plaza2ErrorCode::InvalidConfiguration,
            .message = "publisher post requires explicit message name and payload",
        };
        return outcome;
    }

    void* raw_msg = nullptr;
    const std::string copied_name(message_name);
    ++call_counts_.msgnew;
    const auto allocation_result = shared_->api->pub_msgnew(handle_, kCgKeyName, copied_name.c_str(), &raw_msg);
    outcome.allocation_error = translate_plaza2_result("cg_pub_msgnew", allocation_result);
    if (outcome.allocation_error) {
        return outcome;
    }

    auto* msg = static_cast<CgMsgData*>(raw_msg);
    outcome.runtime_payload_size = msg == nullptr ? 0 : msg->data_size;
    if (msg == nullptr || msg->data == nullptr || msg->data_size != payload.size()) {
        outcome.validation_error = {
            .code = Plaza2ErrorCode::InvalidConfiguration,
            .message = "runtime publisher payload size does not match locked offline command payload",
        };
    } else {
        std::memcpy(msg->data, payload.data(), payload.size());
        msg->user_id = user_id;

        if (measure_timing) {
            outcome.post_started_utc_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count();
            outcome.post_started_steady_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 std::chrono::steady_clock::now().time_since_epoch())
                                                 .count();
        }
        if (measure_stages)
            outcome.publisher_prepare_ns =
                measure_timing
                    ? outcome.post_started_steady_ns -
                          std::chrono::duration_cast<std::chrono::nanoseconds>(prepare_started.time_since_epoch())
                              .count()
                    : std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                                           prepare_started)
                          .count();
        if (until_utc_ms &&
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
                    .count() >= until_utc_ms) {
            outcome.validation_error = {.code = Plaza2ErrorCode::InvalidConfiguration,
                                        .message = "entry expired before cg_pub_post"};
            outcome.free_error = translate_plaza2_result("cg_pub_msgfree", shared_->api->pub_msgfree(handle_, raw_msg));
            return outcome;
        }
        outcome.post_invoked = true;
        ++call_counts_.post;
        const auto post_result = shared_->api->pub_post(handle_, raw_msg, need_reply ? kCgPubNeedReply : 0U);
        if (measure_timing) {
            outcome.post_duration_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count() -
                                       outcome.post_started_steady_ns;
            outcome.post_finished_utc_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               std::chrono::system_clock::now().time_since_epoch())
                                               .count();
        }
        outcome.post_error = translate_plaza2_result("cg_pub_post", post_result);
        outcome.certainty = post_result == kCgErrOk ? Plaza2SubmissionCertainty::Posted
                            : (post_result == kCgErrIncorrectState || post_result == kCgErrInvalidArgument)
                                ? Plaza2SubmissionCertainty::DefinitelyNotSent
                                : Plaza2SubmissionCertainty::PossiblySent;
    }

    const auto free_result = shared_->api->pub_msgfree(handle_, raw_msg);
    outcome.free_error = translate_plaza2_result("cg_pub_msgfree", free_result);
    return outcome;
}

Plaza2Error Plaza2Publisher::close() {
    if (!shared_ || !shared_->api || handle_ == nullptr || shared_->api->pub_close == nullptr) {
        return {};
    }
    return translate_plaza2_result("cg_pub_close", shared_->api->pub_close(handle_));
}

Plaza2Error Plaza2Publisher::destroy() {
    if (!shared_ || !shared_->api || handle_ == nullptr) {
        return {};
    }
    if (shared_->api->pub_destroy == nullptr) {
        return {
            .code = Plaza2ErrorCode::SymbolLoadFailed,
            .message = "loaded CGate runtime does not expose cg_pub_destroy",
        };
    }
    const auto result = shared_->api->pub_destroy(handle_);
    const auto translated = translate_plaza2_result("cg_pub_destroy", result);
    if (!translated) {
        handle_ = nullptr;
        shared_.reset();
    }
    return translated;
}

Plaza2Error Plaza2Publisher::state(std::uint32_t& out_state) const {
    if (!shared_ || !shared_->api || handle_ == nullptr) {
        return {
            .code = Plaza2ErrorCode::AdapterState,
            .runtime_code = kCgErrIncorrectState,
            .message = "publisher state requires a created publisher",
        };
    }
    if (shared_->api->pub_getstate == nullptr) {
        return {
            .code = Plaza2ErrorCode::SymbolLoadFailed,
            .message = "loaded CGate runtime does not expose cg_pub_getstate",
        };
    }
    return translate_plaza2_result("cg_pub_getstate", shared_->api->pub_getstate(handle_, &out_state));
}

bool Plaza2Publisher::is_created() const noexcept {
    return handle_ != nullptr;
}

} // namespace moex::plaza2::cgate
