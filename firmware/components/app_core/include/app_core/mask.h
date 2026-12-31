// Masking the secrets inside JSON settings (tokens, passwords and HTTP headers of the data
// sources) for editors, and putting the stored ones back when an editor saves the list with
// "***" in it. Same rules as the host: host/internal/protocol/mask.go and restore.go.
#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <ArduinoJson.h>

namespace core {

// is_secret_key: does a (possibly dotted) key name a secret ("PRIVATE-TOKEN", "wifi.pass")?
bool is_secret_key(std::string_view key);

// mask_json copies in to out with secrets replaced by "***": the values of secret keys, HTTP
// headers, and secrets inside URLs.
void mask_json(JsonVariantConst in, JsonVariant out);

// restore_sources replaces every "***" in next (the setting "sources" as JSON text) with the
// secret stored in prev. A source is found by its sid, or by its place if it was renamed.
// Returns an error when there is no stored secret, or when the source's URL now goes to
// another server: a hidden token must not be sent there.
std::optional<std::string> restore_sources(std::string &next, std::string_view prev);

} // namespace core
