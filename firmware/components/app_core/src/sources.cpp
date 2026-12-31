#include "app_core/sources.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "app_core/protocol.h"
#include "app_core/time_zone.h"

namespace core {
namespace {

// One row per source type the firmware knows. Sources not listed (proxmox, ha, …) are
// host-only LAN services. Intervals as on the host (host/internal/source).
constexpr SourceInfo kSources[] = {
    {.src = "time", .native = true, .internet = false, .min_s = 60, .default_s = 3600},
    {.src = "weather", .native = true, .internet = true, .min_s = 300, .default_s = 900},
    {.src = "aqi", .native = true, .internet = true, .min_s = 900, .default_s = 1800},
    {.src = "geo", .native = true, .internet = true, .min_s = 3600, .default_s = 21600},
    {.src = "http", .native = true, .internet = true, .min_s = 30, .default_s = 300},
    {.src = "gitlab", .native = false, .internet = true},
    {.src = "calendar", .native = false, .internet = true},
};

} // namespace

std::string json_text(JsonVariantConst v)
{
    return v.is<const char *>() ? std::string(v.as<const char *>()) : std::string();
}

std::string cut_text(std::string s, size_t max)
{
    if (s.size() > max) {
        while (max > 0 && (static_cast<unsigned char>(s[max]) & 0xC0) == 0x80) {
            max--; // inside a character
        }
        s.resize(max);
    }
    return s;
}

std::string coord(double v)
{
    char buf[24];
    std::snprintf(buf, sizeof buf, "%.4f", v);
    return buf;
}

const SourceInfo *source_info(std::string_view src)
{
    for (const SourceInfo &i : kSources) {
        if (i.src == src) {
            return &i;
        }
    }
    return nullptr;
}

std::vector<SourceSpec> configured_sources(const Settings &settings)
{
    JsonDocument cfg;
    deserializeJson(cfg, settings.get("sources"));
    std::vector<SourceSpec> out;
    for (JsonVariantConst c : cfg.as<JsonArrayConst>()) {
        SourceSpec s{.sid = json_text(c["sid"]), .src = json_text(c["src"]), .via = json_text(c["via"]), .every = c["every"] | 0,
                     .params = ""};
        const bool dup = std::any_of(out.begin(), out.end(), [&](const SourceSpec &o) { return o.sid == s.sid; });
        if (!proto::valid_sid(s.sid) || s.src.empty() || dup) {
            continue;
        }
        // Parameters, with the device's location for weather and air quality.
        JsonDocument p;
        p.set(c["p"]);
        if ((s.src == "weather" || s.src == "aqi") && !p["lat"].is<double>()) {
            p["lat"] = settings.number("location.lat");
            p["lon"] = settings.number("location.lon");
        }
        if (!p.isNull()) {
            serializeJson(p, s.params);
        }
        out.push_back(std::move(s));
    }
    const bool has_geo = std::any_of(out.begin(), out.end(), [](const SourceSpec &o) { return o.sid == "geo"; });
    if (settings.flag("location.auto") && !has_geo) {
        out.push_back({.sid = "geo", .src = "geo", .via = "", .every = 0, .params = ""});
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> auto_location(const Settings &settings, const DataStore &store)
{
    const auto lat = store.number("geo.lat"), lon = store.number("geo.lon");
    if (!settings.flag("location.auto") || !lat || !lon || std::abs(*lat) > 90 || std::abs(*lon) > 180) {
        return {};
    }
    // About 100 m: the lookup only knows the city, and NVS shouldn't be written for less.
    const bool moved = std::abs(*lat - settings.number("location.lat")) > 0.001 ||
                       std::abs(*lon - settings.number("location.lon")) > 0.001;
    std::vector<std::pair<std::string, std::string>> out;
    if (moved) {
        out.emplace_back("location.lat", coord(*lat));
        out.emplace_back("location.lon", coord(*lon));
    }
    if (const auto city = store.text("geo.city"); city && !city->empty() && *city != settings.get("location.name")) {
        out.emplace_back("location.name", *city);
    }
    if (const auto tz = store.text("geo.tz"); tz && posix_tz(*tz) && *tz != settings.get("location.tz")) {
        out.emplace_back("location.tz", *tz);
    }
    if (!out.empty()) {
        out.emplace_back("location.auto", "true"); // keeps it on (see Settings::set_many)
    }
    return out;
}

bool device_native(std::string_view src)
{
    const SourceInfo *i = source_info(src);
    return i != nullptr && i->native;
}

bool needs_internet(std::string_view src)
{
    const SourceInfo *i = source_info(src);
    return i != nullptr && i->internet;
}

void store_weather(DataStore &store, JsonVariantConst m, Origin origin, uint32_t ttl_ms)
{
    std::vector<Write> w;
    auto put = [&](std::string key, auto v) { w.push_back({std::move(key), Value(std::move(v)), origin, ttl_ms}); };
    const JsonVariantConst now = m["now"];
    for (const char *k : {"temp", "feels", "hum", "code", "wind", "is_day"}) {
        if (now[k].is<double>()) {
            put(std::string("weather.now.") + k, now[k].as<double>());
        }
    }
    if (m["rain_next_2h"].is<JsonArrayConst>()) {
        double rain = 0;
        for (JsonVariantConst r : m["rain_next_2h"].as<JsonArrayConst>()) {
            rain += r | 0.0;
        }
        put("weather.rain_next_2h", std::round(rain * 10) / 10);
    }
    // The forecast: weather.day0 (today) … weather.day2.
    int i = 0;
    for (JsonVariantConst day : m["days"].as<JsonArrayConst>()) {
        if (i >= kForecastDays) {
            break;
        }
        const std::string p = "weather.day" + std::to_string(i++) + ".";
        put(p + "d", std::string(day["d"] | ""));
        for (const char *k : {"min", "max", "code", "pop"}) {
            if (day[k].is<double>()) {
                put(p + k, day[k].as<double>());
            }
        }
        put(p + "sunrise", std::string(day["sunrise"] | ""));
        put(p + "sunset", std::string(day["sunset"] | ""));
    }
    store.put_many(std::move(w));
}

std::vector<std::string> store_data(DataStore &store, JsonObjectConst kv, Origin origin, uint32_t ttl_ms)
{
    std::vector<std::string> sids;
    std::vector<Write> w;
    for (JsonPairConst p : kv) {
        const std::string_view key(p.key().c_str(), p.key().size());
        const Origin o = key.substr(0, 5) == "user." ? Origin::Push : origin;
        const JsonVariantConst v = p.value();
        if (v.is<bool>()) {
            w.push_back({std::string(key), v.as<bool>(), o, ttl_ms});
        } else if (v.is<double>()) {
            w.push_back({std::string(key), v.as<double>(), o, ttl_ms});
        } else if (v.is<const char *>()) {
            w.push_back({std::string(key), std::string(v.as<const char *>()), o, ttl_ms});
        } else {
            continue;
        }
        if (const size_t dot = key.find('.'); dot != std::string_view::npos) {
            std::string sid(key.substr(0, dot));
            if (std::find(sids.begin(), sids.end(), sid) == sids.end()) {
                sids.push_back(std::move(sid));
            }
        }
    }
    store.put_many(std::move(w));
    return sids;
}

} // namespace core
