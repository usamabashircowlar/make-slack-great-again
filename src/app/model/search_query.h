// What a typed search means: the modifiers msga understands itself (from:,
// in:, before:, after:, on:) taken out of the text and resolved against the
// Store, the rest (words, "quoted phrases", -exclusions, has:, is: …) left as
// typed for the service. A modifier naming somebody or something the Store
// doesn't know stays in the text too: the service may know better.
#pragma once

#include "app/model/backend.h"

#include <string>
#include <string_view>
#include <vector>

namespace model {

// `today`: the local day (base::localDay) "today" and "yesterday" count from.
Backend::SearchQuery parseSearch(const Store &store, std::string_view text, int64_t today);

// The words and phrases to mark in a result, case-folded: no modifiers, no
// exclusions, no quotes.
std::vector<std::string> searchTerms(std::string_view text);

// The from: / in: value being typed at the text's end (no space after it
// yet): what the suggestions complete. `start`: the token's first byte.
struct SearchToken {
    enum class Kind : uint8_t { None, From, In } kind = Kind::None;
    size_t      start                                 = 0;
    std::string prefix; // "from:" / "in:", with a leading '-' when excluded
    std::string value;  // typed so far, without '@' / '#'
};
SearchToken openToken(std::string_view text);

// `text` without its modifiers of these names ("after:"), spaces tidied.
std::string withoutModifiers(std::string_view text, std::vector<std::string_view> names);

} // namespace model
