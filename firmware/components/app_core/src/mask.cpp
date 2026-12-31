#include "app_core/mask.h"

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <vector>

#include "app_core/settings.h"
#include "app_core/sources.h"

namespace core {
namespace {

// Keep these lists in sync with host/internal/protocol/mask.go.
constexpr std::array<std::string_view, 11> kSecretWords = {"token", "secret", "password", "passwd", "authorization",
                                                           "api_key", "apikey", "access_key", "private_key", "cookie",
                                                           "_pass"};
constexpr std::array<std::string_view, 6> kPublicHeaders = {"accept", "accept_language", "accept_encoding",
                                                            "content_type", "user_agent", "cache_control"};
constexpr std::array<std::string_view, 4> kUrlSecrets = {"key", "appid", "sig", "signature"};

template <size_t N> bool contains(const std::array<std::string_view, N> &list, std::string_view s)
{
    return std::find(list.begin(), list.end(), s) != list.end();
}

std::string normal(std::string_view key)
{
    std::string s(key);
    for (char &c : s) {
        c = c == '-' ? '_' : c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
    }
    return s;
}

struct UrlParts {
    std::string_view scheme, authority, rest; // "https://", "user:pw@host:1", "/path?query"
};

std::optional<UrlParts> split_url(std::string_view s)
{
    const size_t i = s.find("://");
    if (i == std::string_view::npos) {
        return std::nullopt;
    }
    if (const std::string p = normal(s.substr(0, i)); p != "http" && p != "https") {
        return std::nullopt;
    }
    const std::string_view rest = s.substr(i + 3);
    const size_t end = std::min(rest.find_first_of("/?#"), rest.size());
    return UrlParts{s.substr(0, i + 3), rest.substr(0, end), rest.substr(end)};
}

// map_url replaces every secret in an http(s) URL with f(name, value): the password (or the
// only part) before the "@", and query parameters with a secret name.
using Replace = std::function<std::string(std::string_view name, std::string_view value)>;

std::string map_url(std::string_view s, const Replace &f)
{
    const auto u = split_url(s);
    if (!u) {
        return std::string(s);
    }
    std::string out(u->scheme);
    const size_t at = u->authority.rfind('@');
    if (at != std::string_view::npos && at > 0) {
        const std::string_view info = u->authority.substr(0, at);
        const size_t colon = info.find(':');
        if (colon == std::string_view::npos) {
            out += f("@", info);
        } else {
            out += info.substr(0, colon + 1);
            if (colon + 1 < info.size()) {
                out += f("@", info.substr(colon + 1));
            }
        }
        out += u->authority.substr(at);
    } else {
        out += u->authority;
    }
    const size_t hash = std::min(u->rest.find('#'), u->rest.size());
    std::string_view rest = u->rest.substr(0, hash);
    const size_t q = std::min(rest.find('?'), rest.size());
    out += rest.substr(0, q);
    rest.remove_prefix(q);
    while (!rest.empty()) { // each turn starts at the '?' or a '&'
        out += rest.front();
        rest.remove_prefix(1);
        const size_t end = std::min(rest.find('&'), rest.size());
        const std::string_view param = rest.substr(0, end);
        rest.remove_prefix(end);
        const size_t eq = param.find('=');
        if (eq != std::string_view::npos && eq + 1 < param.size() &&
            (is_secret_key(param.substr(0, eq)) || contains(kUrlSecrets, normal(param.substr(0, eq))))) {
            out += param.substr(0, eq + 1);
            out += f(param.substr(0, eq), param.substr(eq + 1));
        } else {
            out += param;
        }
    }
    out += u->rest.substr(hash);
    return out;
}

// origin is where a URL goes: scheme, host and port. "" for anything unusual.
std::string origin(std::string_view s)
{
    const auto u = split_url(s);
    if (!u || s.find_first_of("\\ \t\r\n") != std::string_view::npos) {
        return "";
    }
    const size_t at = u->authority.rfind('@');
    std::string out(u->scheme);
    out += u->authority.substr(at == std::string_view::npos ? 0 : at + 1);
    for (char &c : out) {
        c = c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
    }
    return out;
}

void mask(JsonVariantConst in, JsonVariant out, std::string_view parent)
{
    if (in.is<JsonObjectConst>()) {
        JsonObject o = out.to<JsonObject>();
        for (JsonPairConst kv : in.as<JsonObjectConst>()) {
            const std::string_view key(kv.key().c_str(), kv.key().size());
            const JsonVariantConst v = kv.value();
            if (parent == "pick") { // names chosen by the user → where the value is
                o[kv.key()].set(v);
            } else if (is_secret_key(key) || (parent == "headers" && !contains(kPublicHeaders, normal(key)))) {
                const bool empty = v.is<const char *>() && v.as<std::string>().empty();
                o[kv.key()] = empty ? std::string() : std::string(Settings::kMasked);
            } else {
                mask(v, o[kv.key()].to<JsonVariant>(), key);
            }
        }
    } else if (in.is<JsonArrayConst>()) {
        JsonArray a = out.to<JsonArray>();
        for (JsonVariantConst v : in.as<JsonArrayConst>()) {
            mask(v, a.add<JsonVariant>(), "");
        }
    } else if (in.is<const char *>()) {
        out.set(map_url(in.as<std::string>(),
                        [](std::string_view, std::string_view) { return std::string(Settings::kMasked); }));
    } else {
        out.set(in);
    }
}

bool has_masked(JsonVariantConst v)
{
    if (v.is<JsonObjectConst>()) {
        for (JsonPairConst kv : v.as<JsonObjectConst>()) {
            if (has_masked(kv.value())) {
                return true;
            }
        }
        return false;
    }
    if (v.is<JsonArrayConst>()) {
        for (JsonVariantConst x : v.as<JsonArrayConst>()) {
            if (has_masked(x)) {
                return true;
            }
        }
        return false;
    }
    const std::string s = json_text(v);
    bool found = s == Settings::kMasked;
    map_url(s, [&](std::string_view, std::string_view value) {
        found = found || value == Settings::kMasked;
        return std::string(value);
    });
    return found;
}

// restore puts the secrets of prev into v where it is masked; false if one is missing.
bool restore(JsonVariant v, JsonVariantConst prev)
{
    if (v.is<JsonObject>()) {
        for (JsonPair kv : v.as<JsonObject>()) {
            if (!restore(kv.value(), prev[kv.key()])) {
                return false;
            }
        }
        return true;
    }
    if (v.is<JsonArray>()) {
        size_t i = 0;
        for (JsonVariant x : v.as<JsonArray>()) {
            if (!restore(x, prev[i++])) {
                return false;
            }
        }
        return true;
    }
    if (!has_masked(v)) {
        return true;
    }
    const std::string s = json_text(v);
    if (s == Settings::kMasked) {
        if (prev.isNull() || (prev.is<const char *>() && json_text(prev).empty())) {
            return false;
        }
        v.set(prev);
        return true;
    }
    // A URL: by name, and in order when a name comes twice.
    std::map<std::string, std::vector<std::string>, std::less<>> stored;
    map_url(json_text(prev), [&](std::string_view name, std::string_view value) {
        stored[std::string(name)].emplace_back(value);
        return std::string(value);
    });
    std::map<std::string, size_t, std::less<>> used;
    bool ok = true;
    const std::string full = map_url(s, [&](std::string_view name, std::string_view value) {
        const size_t n = used[std::string(name)]++;
        if (value != Settings::kMasked) {
            return std::string(value);
        }
        const auto it = stored.find(name);
        if (it == stored.end() || n >= it->second.size()) {
            ok = false;
            return std::string();
        }
        return it->second[n];
    });
    v.set(full);
    return ok;
}

JsonVariantConst find_sid(JsonArrayConst list, const std::string &sid)
{
    for (JsonVariantConst v : list) {
        if (json_text(v["sid"]) == sid) {
            return v;
        }
    }
    return {};
}

} // namespace

bool is_secret_key(std::string_view key)
{
    if (const size_t dot = key.rfind('.'); dot != std::string_view::npos) {
        key.remove_prefix(dot + 1);
    }
    const std::string k = normal(key);
    return k == "pass" || std::any_of(kSecretWords.begin(), kSecretWords.end(),
                                      [&](std::string_view w) { return k.ends_with(w); });
}

void mask_json(JsonVariantConst in, JsonVariant out)
{
    mask(in, out, "");
}

std::optional<std::string> restore_sources(std::string &next, std::string_view prev)
{
    JsonDocument doc, old_doc;
    if (deserializeJson(doc, next) || !doc.is<JsonArray>() || !has_masked(doc.as<JsonVariantConst>())) {
        return std::nullopt;
    }
    deserializeJson(old_doc, prev.data(), prev.size());
    const JsonArrayConst old = old_doc.as<JsonArrayConst>();
    size_t i = 0;
    for (JsonVariant v : doc.as<JsonArray>()) {
        const size_t place = i++;
        if (!has_masked(v)) {
            continue;
        }
        const std::string sid = json_text(v["sid"]);
        JsonVariantConst match = find_sid(old, sid);
        if (match.isNull() && place < old.size() &&
            find_sid(doc.as<JsonArrayConst>(), json_text(old[place]["sid"])).isNull()) {
            match = old[place]; // renamed
        }
        if (!match.isNull() && origin(json_text(v["p"]["url"])) != origin(json_text(match["p"]["url"]))) {
            return "sources: " + sid + ": the address changed, enter its token or password again";
        }
        if (!restore(v, match)) {
            return "sources: " + sid + ": enter its token or password (*** stands for a stored one)";
        }
    }
    next.clear();
    serializeJson(doc, next);
    return std::nullopt;
}

} // namespace core
