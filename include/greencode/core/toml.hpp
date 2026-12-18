#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "greencode/core/json.hpp"

namespace greencode::toml {

// Parses TOML 1.0 (tables, dotted keys, array-of-tables [[...]], inline tables/arrays,
// basic/literal/multiline strings, numbers, booleans) into a Json Object tree.
std::optional<Json> parse(std::string_view input, std::string* error_out = nullptr);

// Serializes a Json Object tree into readable TOML.
std::string dump(const Json& root);

}  // namespace greencode::toml
