#pragma once

#include "moex/twime_sbe/twime_types.hpp"

#include <string_view>

namespace moex::twime_sbe {

// Deterministic, schema-valid sample values for synthetic scenarios and tests. Not market data.
[[nodiscard]] TwimeFieldValue twime_sample_field_value(const TwimeFieldMetadata& field);

// A request for the named message with every field set to its sample value. An unknown name yields a request
// with template_id 0 and no fields.
[[nodiscard]] TwimeEncodeRequest make_twime_sample_request(std::string_view message_name);

} // namespace moex::twime_sbe
