#pragma once

#include <string>

namespace moex::logging {

enum class SecretKind { Password, RefreshToken, SessionSecret, PrivateKey, AuthorizationHeader, AccountIdentifier };

struct RedactionRule {
    SecretKind kind;
    bool deterministic = true;
    bool allow_partial_identifier = false;
};

inline std::string redact_value(SecretKind kind, const std::string& value) {
    if (value.empty())
        return {};
    if (kind == SecretKind::AccountIdentifier && value.size() > 4) {
        return value.substr(0, 2) + "***" + value.substr(value.size() - 2);
    }
    return "[REDACTED]";
}

} // namespace moex::logging
