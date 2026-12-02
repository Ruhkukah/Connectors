#include "moex/plaza2/cgate/plaza2_full_order_log_refdata.hpp"
#include "moex/plaza2/cgate/plaza2_runtime.hpp"
#include <algorithm>
#include <charconv>
#include <cstring>
#include <stdexcept>

namespace moex::plaza2::cgate {
namespace {
void require(bool ok, std::string_view detail = "column encoding") {
    if (!ok)
        throw std::runtime_error("invalid FOL negotiated REFDATA row: " + std::string(detail));
}
std::string hex(std::span<const std::byte> bytes) {
    constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (auto byte : bytes) {
        auto n = std::to_integer<unsigned>(byte);
        out += digits[n >> 4];
        out += digits[n & 15];
    }
    return out;
}
bool token(std::string_view value) {
    return !value.empty() && value.size() <= 128 &&
           value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789.") == value.npos;
}
std::string effective_value(const FullOrderLogNativeColumn& c) {
    auto value = c.raw_hex;
    if (c.type.starts_with('c')) {
        for (std::size_t i = 0; i < value.size(); i += 2)
            if (value.compare(i, 2, "00") == 0) {
                value.resize(i);
                break;
            }
    } else if (c.type == "t") {
        require(value.size() == 20, c.name);
        value.erase(14, 2); // cg_time_t's alignment byte before the little-endian millisecond
    }
    return value;
}
const FullOrderLogNativeColumn* field(const FullOrderLogNativeRow& row, std::string_view name) {
    const auto it = std::ranges::lower_bound(row.columns, name, {}, &FullOrderLogNativeColumn::name);
    return it != row.columns.end() && it->name == name ? &*it : nullptr;
}
std::int64_t integer(const FullOrderLogNativeRow& row, std::string_view name, std::string_view type) {
    const auto* c = field(row, name);
    require(c && !c->is_null && c->type == type && c->raw_hex.size() == (type == "i8" ? 16 : 8), name);
    std::uint64_t value{};
    for (std::size_t i = 0; i < c->raw_hex.size(); i += 2) {
        unsigned n{};
        auto p = c->raw_hex.data() + i;
        require(std::from_chars(p, p + 2, n, 16).ec == std::errc{});
        value |= static_cast<std::uint64_t>(n) << (4 * i);
    }
    return type == "i8" ? static_cast<std::int64_t>(value) : static_cast<std::int32_t>(value);
}
void finish(FullOrderLogNativeRow& row) {
    const bool session = row.table == "fut_sess_contents";
    require(session || row.table == "fut_instruments");
    std::string canonical;
    std::string_view previous;
    for (const auto& c : row.columns) {
        require(token(c.name) && token(c.type) && previous < c.name && !c.raw_hex.empty() &&
                    c.raw_hex.size() % 2 == 0 && c.raw_hex.find_first_not_of("0123456789abcdef") == std::string::npos,
                c.name);
        previous = c.name;
        if (c.name == "replRev" || c.name == "settlement_price" ||
            (session && (c.name == "state" || c.name == "limit_up" || c.name == "limit_down")))
            continue;
        canonical += c.name + ":" + c.type + (c.is_null ? ":1:" : ":0:") + effective_value(c) + "\n";
    }
    row.isin_id = integer(row, "isin_id", "i4");
    row.repl_id = integer(row, "replID", "i8");
    row.repl_rev = integer(row, "replRev", "i8");
    row.repl_act = integer(row, "replAct", "i8");
    if (session)
        row.sess_id = integer(row, "sess_id", "i4");
    require(row.isin_id > 0 && row.repl_rev > 0, "row key/revision");
    row.fixed_sha256 = plaza2_sha256_hex(canonical);
}
} // namespace

FullOrderLogNativeRowPtr full_order_log_native_row(const Plaza2ListenerEvent& e, std::span<const std::int64_t> ids) {
    if (ids.empty() || !e.raw_table ||
        (e.table_code != generated::TableCode::kFortsRefdataReplFutInstruments &&
         e.table_code != generated::TableCode::kFortsRefdataReplFutSessContents))
        return {};
    const auto& t = *e.raw_table;
    const auto id = std::ranges::find(t.fields, "isin_id", &Plaza2RawFieldBinding::name);
    if (id == t.fields.end() || id->type_token != "i4" || id->size != 4 || id->offset > e.raw_payload.size() ||
        4 > e.raw_payload.size() - id->offset || (id->index < e.raw_nulls.size() && e.raw_nulls[id->index]))
        return {};
    std::int32_t isin{};
    std::memcpy(&isin, e.raw_payload.data() + id->offset, sizeof isin);
    if (std::ranges::find(ids, isin) == ids.end())
        return {};
    require(e.raw_payload.size() == t.row_size && t.fields.size() <= 256, "payload length");
    auto row = std::make_shared<FullOrderLogNativeRow>();
    row->table = t.name;
    for (const auto& f : t.fields) {
        require(f.offset <= e.raw_payload.size() && f.size <= e.raw_payload.size() - f.offset, f.name);
        row->columns.push_back({f.name, f.type_token, hex(e.raw_payload.subspan(f.offset, f.size)),
                                f.index < e.raw_nulls.size() && e.raw_nulls[f.index] != 0});
    }
    std::ranges::sort(row->columns, {}, &FullOrderLogNativeColumn::name);
    finish(*row);
    return row;
}

std::string encode_full_order_log_native_row(const FullOrderLogNativeRow& row) {
    std::string result;
    for (const auto& col : row.columns) {
        if (!result.empty())
            result += ',';
        result += col.name + ":" + col.type + (col.is_null ? ":1:" : ":0:") + col.raw_hex;
    }
    return result;
}
FullOrderLogNativeRowPtr decode_full_order_log_native_row(std::string_view table, std::string_view columns,
                                                          std::string_view digest) {
    if (columns.empty()) {
        require(digest.empty());
        return {};
    }
    auto row = std::make_shared<FullOrderLogNativeRow>();
    row->table = table;
    while (!columns.empty()) {
        auto comma = columns.find(',');
        auto item = columns.substr(0, comma);
        const auto take = [&]() {
            const auto idx = item.find(':');
            require(idx != item.npos);
            std::string text(item.substr(0, idx));
            item.remove_prefix(idx + 1);
            return text;
        };
        auto name = take(), type = take(), null = take();
        require((null == "0" || null == "1") && row->columns.size() < 256);
        row->columns.push_back({std::move(name), std::move(type), std::string(item), null == "1"});
        if (comma == columns.npos)
            break;
        columns.remove_prefix(comma + 1);
        require(!columns.empty());
    }
    finish(*row);
    require(row->fixed_sha256 == digest);
    return row;
}
std::string full_order_log_changed_columns(const FullOrderLogDefinitionIdentity& before,
                                           const FullOrderLogDefinitionIdentity& after) {
    std::string result;
    const auto diff = [&](const auto& a, const auto& b) {
        if (!a || !b || a == b)
            return;
        const auto show = [](const auto& c) { return c.type + (c.is_null ? ":null:" : ":") + effective_value(c); };
        const auto report = [&](const auto& name, const auto& old_value, const auto& new_value) {
            if (!result.empty())
                result += " ";
            result += a->table + "." + name + "=" + old_value + "->" + new_value;
        };
        for (const auto& old : a->columns) {
            const auto* next = field(*b, old.name);
            if (!next || show(*next) != show(old))
                report(old.name, show(old), next ? show(*next) : "missing");
        }
        for (const auto& next : b->columns)
            if (!field(*a, next.name))
                report(next.name, "missing", show(next));
    };
    diff(before.future_instruments_row, after.future_instruments_row);
    diff(before.future_sess_contents_row, after.future_sess_contents_row);
    return result;
}
} // namespace moex::plaza2::cgate
