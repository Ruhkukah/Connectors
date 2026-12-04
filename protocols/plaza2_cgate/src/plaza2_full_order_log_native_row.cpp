#include "moex/plaza2/cgate/plaza2_full_order_log_refdata.hpp"
#include "moex/plaza2/cgate/plaza2_runtime.hpp"
#include "moex/plaza2/cgate/plaza2_private_state_bridge.hpp"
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
void validate_width(const FullOrderLogNativeColumn& c) {
    std::string_view t(c.type);
    const auto number = [&](std::string_view token) {
        unsigned n{};
        auto [end, ec] = std::from_chars(token.data(), token.data() + token.size(), n);
        require(ec == std::errc{} && end == token.end() && n < 32768, c.name);
        return n;
    };
    if (t == "t")
        require(c.raw_hex.size() == 20, c.name);
    else if (t.starts_with('i') || t.starts_with('u'))
        require(c.raw_hex.size() == 2U * number(t.substr(1)), c.name);
    else if (t.starts_with('c'))
        require(c.raw_hex.size() == 2U * (number(t.substr(1)) + 1), c.name);
    else if (t.starts_with('d')) {
        auto dot = t.find('.');
        require(dot != t.npos, c.name);
        auto digits = number(t.substr(1, dot - 1)), scale = number(t.substr(dot + 1));
        require(scale <= digits && c.raw_hex.size() == 2U * (2 + (digits - scale + 1) / 2 + (scale + 1) / 2), c.name);
    }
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
std::int64_t integer(const FullOrderLogNativeRow& row, std::string_view name, std::string_view type,
                     bool nullable = false) {
    const auto* c = field(row, name);
    if (nullable && c && c->is_null)
        return 0;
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
    std::string canonical, layout_text;
    Plaza2RawTableBinding layout{.name = row.table};
    std::string_view previous;
    for (const auto& c : row.columns) {
        require(token(c.name) && token(c.type) && previous < c.name && !c.raw_hex.empty() &&
                    c.raw_hex.size() % 2 == 0 && c.raw_hex.find_first_not_of("0123456789abcdef") == std::string::npos,
                c.name);
        validate_width(c);
        layout_text += c.name + "," + c.type + "\n";
        layout.fields.push_back({.name = c.name, .type_token = c.type});
        previous = c.name;
        if (c.name == "replRev" || c.name == "settlement_price" ||
            (session && (c.name == "state" || c.name == "limit_up" || c.name == "limit_down")))
            continue;
        canonical += c.name + ":" + c.type + (c.is_null ? ":1:" : ":0:") + effective_value(c) + "\n";
    }
    row.repl_act = integer(row, "replAct", "i8");
    row.isin_id = integer(row, "isin_id", "i4", row.repl_act != 0);
    row.repl_id = integer(row, "replID", "i8");
    row.repl_rev = integer(row, "replRev", "i8");
    if (session)
        row.sess_id = integer(row, "sess_id", "i4", row.repl_act != 0);
    require((row.repl_act || (row.isin_id > 0 && (!session || row.sess_id > 0))) && row.repl_id > 0 && row.repl_rev > 0,
            "row key/revision");
    row.layout_sha256 = plaza2_sha256_hex(layout_text);
    const auto present = [&](std::string_view name) {
        auto* c = field(row, name);
        return c && !c->is_null;
    };
    row.terms_proven = !row.repl_act && full_order_log_definition_table_layout_known(layout) &&
                       present("settlement_price") &&
                       (!session || (present("state") && present("limit_up") && present("limit_down")));
    row.fixed_sha256 = plaza2_sha256_hex(canonical);
}
} // namespace

bool full_order_log_clearing_republish(const FullOrderLogNativeRow& before, const FullOrderLogNativeRow& after) {
    if (!before.terms_proven || !after.terms_proven || before.table != after.table ||
        before.layout_sha256 != after.layout_sha256 || before.columns.size() != after.columns.size() ||
        before.repl_rev >= after.repl_rev)
        return false;
    bool clearing_changed = false;
    for (std::size_t n = 0; n < before.columns.size(); ++n) {
        const auto& a = before.columns[n];
        const auto& b = after.columns[n];
        if (a.name != b.name || a.type != b.type || a.is_null != b.is_null)
            return false;
        if (a.raw_hex == b.raw_hex || effective_value(a) == effective_value(b))
            continue;
        if (a.name == "replRev")
            continue;
        if (!a.is_null && before.table == "fut_sess_contents" &&
            (a.name == "state" || a.name == "limit_up" || a.name == "limit_down"))
            continue;
        if (a.is_null ||
            (a.name != "settlement_price" && a.name != "settlement_price_clr" && a.name != "step_price_clr"))
            return false;
        clearing_changed = true;
    }
    return clearing_changed;
}

FullOrderLogNativeRowPtr FullOrderLogNativeRows::owner(generated::TableCode table, std::int64_t id) const {
    auto it = physical_.find({table, id});
    return it == physical_.end() ? nullptr : it->second;
}
FullOrderLogNativeRowPtr FullOrderLogNativeRows::current(std::int64_t isin, generated::TableCode table,
                                                         std::int32_t session) const {
    auto it = natural_.find({isin, table, session});
    return it == natural_.end() ? nullptr : it->second;
}
void FullOrderLogNativeRows::erase(generated::TableCode table, std::int64_t id) {
    if (auto old = owner(table, id)) {
        natural_.erase({old->isin_id, table, old->sess_id});
        physical_.erase({table, id});
    }
}
void FullOrderLogNativeRows::apply(generated::TableCode table, FullOrderLogNativeRowPtr row) {
    erase(table, row->repl_id);
    if (!row->repl_act) {
        if (auto previous = current(row->isin_id, table, row->sess_id))
            erase(table, previous->repl_id);
        natural_[{row->isin_id, table, row->sess_id}] = row;
        physical_[{table, row->repl_id}] = std::move(row);
    }
}

FullOrderLogNativeRowPtr full_order_log_native_row(const Plaza2ListenerEvent& e, std::span<const std::int64_t> ids,
                                                   const FullOrderLogNativeRows* owners, std::int64_t* displaced) {
    if (ids.empty() || !e.raw_table ||
        (e.table_code != generated::TableCode::kFortsRefdataReplFutInstruments &&
         e.table_code != generated::TableCode::kFortsRefdataReplFutSessContents))
        return {};
    const auto& t = *e.raw_table;
    const auto read = [&](std::string_view name, auto& value) {
        auto it = std::ranges::find(t.fields, name, &Plaza2RawFieldBinding::name);
        if (it == t.fields.end() || it->size != sizeof(value) || it->type_token != (sizeof(value) == 4 ? "i4" : "i8") ||
            it->offset > e.raw_payload.size() || it->size > e.raw_payload.size() - it->offset ||
            (it->index < e.raw_nulls.size() && e.raw_nulls[it->index]))
            return false;
        std::memcpy(&value, e.raw_payload.data() + it->offset, sizeof(value));
        return true;
    };
    std::int32_t isin{};
    const bool selected = read("isin_id", isin) && std::ranges::find(ids, isin) != ids.end();
    std::int64_t physical{}, act{};
    FullOrderLogNativeRowPtr owner;
    if (owners && read("replID", physical))
        owner = owners->owner(e.table_code, physical);
    if (!selected && !owner)
        return {};
    if (!selected && owner && read("replAct", act) && act == 0) {
        if (displaced)
            *displaced = physical;
        return {}; // Its physical ID now belongs to an unselected instrument.
    }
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
    require(row->layout_sha256 == full_order_log_layout_sha256(t), "OPEN inventory differs from copied columns");
    if (row->repl_act && owner) {
        require((!row->isin_id || row->isin_id == owner->isin_id) && (!row->sess_id || row->sess_id == owner->sess_id),
                "tombstone ownership conflict");
        row->isin_id = owner->isin_id;
        row->sess_id = owner->sess_id;
    }
    return row;
}

std::string encode_full_order_log_native_row(const FullOrderLogNativeRow& row) {
    std::string result;
    for (const auto& col : row.columns) {
        if (!result.empty())
            result += ',';
        result += col.name + ":" + col.type + (col.is_null ? ":1:" : ":0:") + col.raw_hex;
    }
    return row.layout_sha256 + "|" + result;
}
FullOrderLogNativeRowPtr decode_full_order_log_native_row(std::string_view table, std::string_view columns,
                                                          std::string_view digest) {
    if (columns.empty()) {
        require(digest.empty());
        return {};
    }
    require(columns.size() > 65 && columns[64] == '|', "layout digest");
    const auto declared_layout = columns.substr(0, 64);
    columns.remove_prefix(65);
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
    require(row->fixed_sha256 == digest && row->layout_sha256 == declared_layout, "fixed or layout digest");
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
