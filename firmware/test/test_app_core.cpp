#include <doctest/doctest.h>

#include <fstream>
#include <string>

#include <ArduinoJson.h>

#include "app_core/data_store.h"
#include "app_core/mask.h"
#include "app_core/settings.h"
#include "app_core/settings_json.h"
#include "app_core/units.h"

using core::Origin;

namespace {
struct FakeClock {
    uint32_t ms = 1000;
    core::DataStore::NowMs fn()
    {
        return [this] { return ms; };
    }
};
} // namespace

TEST_CASE("DataStore keeps fresh higher-priority values, like the emulator")
{
    FakeClock clock;
    core::DataStore store(clock.fn());
    CHECK(store.put("indoor.temp", 21.5, Origin::Local, 60000));
    CHECK_FALSE(store.put("indoor.temp", 30.0, Origin::Host, 60000)); // local wins while fresh
    CHECK(store.number("indoor.temp") == 21.5);
    CHECK(store.put("indoor.temp", 22.0, Origin::Local, 60000)); // same origin replaces

    clock.ms += 61000; // the local value goes stale …
    CHECK_FALSE(store.number("indoor.temp").has_value());
    CHECK(store.get("indoor.temp")->stale);
    CHECK(store.put("indoor.temp", 30.0, Origin::Host, 60000)); // … so a lower origin may replace it
    CHECK(store.number("indoor.temp") == 30.0);

    CHECK(store.put("weather.now.temp", 8.4, Origin::Device, 900000));
    CHECK(store.put("weather.now.temp", 8.6, Origin::Host, 900000)); // device and host rank the same
    CHECK(store.put("user.coffee", 3.0, Origin::Push, 0));          // ttl 0: never stale
    clock.ms += 10'000'000;
    CHECK(store.number("user.coffee") == 3.0);
}

TEST_CASE("DataStore: types, prefixes, version, capacity")
{
    FakeClock clock;
    core::DataStore store(clock.fn());
    const uint32_t v0 = store.version();
    store.put("weather.now.desc", std::string("Overcast"), Origin::Host, 0);
    store.put("weather.now.temp", 8.4, Origin::Host, 0);
    store.put("indoor.hum", 44.0, Origin::Local, 0);
    CHECK(store.version() == v0 + 3);
    CHECK(store.text("weather.now.desc") == "Overcast");
    CHECK_FALSE(store.number("weather.now.desc").has_value()); // wrong type
    CHECK(store.items("weather.").size() == 2);
    CHECK(store.items("weather.")[0].first == "weather.now.desc"); // sorted
    store.remove("indoor.hum");
    CHECK_FALSE(store.get("indoor.hum").has_value());
    CHECK(store.version() == v0 + 4);

    for (size_t i = store.items().size(); i < core::DataStore::kMaxEntries; i++) {
        REQUIRE(store.put("k" + std::to_string(i), 1.0, Origin::Push, 0));
    }
    CHECK_FALSE(store.put("one.too.many", 1.0, Origin::Push, 0));
    CHECK(store.put("weather.now.temp", 9.0, Origin::Host, 0)); // existing keys still update
}

TEST_CASE("DataStore: a full store drops the entry that went stale first")
{
    FakeClock clock;
    core::DataStore store(clock.fn());
    store.put("gone.a", 1.0, Origin::Host, 1000);  // stale after 1 s
    store.put("gone.b", 1.0, Origin::Host, 5000);  // stale after 5 s
    store.put("user.keep", 1.0, Origin::Push, 0);  // never stale
    for (size_t i = store.items().size(); i < core::DataStore::kMaxEntries; i++) {
        REQUIRE(store.put("k" + std::to_string(i), 1.0, Origin::Push, 0));
    }
    CHECK_FALSE(store.put("new.a", 2.0, Origin::Host, 0)); // nothing stale yet

    clock.ms += 2000; // gone.a is stale
    CHECK(store.put("new.a", 2.0, Origin::Host, 0));
    CHECK_FALSE(store.get("gone.a"));
    CHECK_FALSE(store.put("new.b", 2.0, Origin::Host, 0));

    clock.ms += 10000; // gone.b too
    CHECK(store.put("new.b", 2.0, Origin::Host, 0));
    CHECK_FALSE(store.get("gone.b"));
    CHECK(store.number("user.keep") == 1.0);
    CHECK(store.items().size() == core::DataStore::kMaxEntries);
}

TEST_CASE("DataStore: put_many takes a result at once, with one version change")
{
    FakeClock clock;
    core::DataStore store(clock.fn());
    store.put("geo.lat", 1.0, Origin::Local, 0);
    const uint32_t v0 = store.version();
    CHECK(store.put_many({{"geo.lat", 51.2, Origin::Device, 0}, {"geo.lon", 6.8, Origin::Device, 0}}) == 1);
    CHECK(store.version() == v0 + 1);
    CHECK(store.number("geo.lat") == 1.0); // the higher origin stays, as with put
    CHECK(store.number("geo.lon") == 6.8);
    CHECK(store.put_many({}) == 0);
    CHECK(store.version() == v0 + 1);
}

TEST_CASE("ttl_ms: seconds to ms, cut at 21 days")
{
    CHECK(core::ttl_ms(0) == 0);
    CHECK(core::ttl_ms(3600) == 3'600'000);
    CHECK(core::ttl_ms(5'000'000) == core::kMaxTtlS * 1000u); // would wrap a uint32 in ms
}

TEST_CASE("Settings: defaults, validation, secrets, persistence")
{
    core::MemoryStorage storage;
    {
        core::Settings s(storage);
        CHECK(s.number("ui.brightness_day") == 200);
        CHECK(s.get("units.temp") == "C");
        CHECK(s.flag("sound.enabled"));

        CHECK(s.set("ui.brightness_day", "300").value().find("0 to 255") != std::string::npos);
        CHECK(s.set("ui.night_from", "7.5").has_value()); // whole numbers only
        CHECK(s.set("units.temp", "K").value().find("C, F") != std::string::npos);
        CHECK(s.set("sound.enabled", "yes").has_value());
        CHECK(s.set("ui.pages", "eyes").has_value()); // JSON required
        // JSON settings are parsed, not only looked at by their first character.
        CHECK(s.set("sources", "[oops").has_value());
        CHECK(s.set("sources", R"({"sid":"a","src":"http"})") == "sources must be a JSON list");
        CHECK(s.set("sources", R"([{"sid":"a"}])") == "sources: every entry needs sid and src");
        CHECK(s.set("sources", R"([{"sid":"a","src":"http"},{"sid":"a","src":"aqi"}])") ==
              "sources: duplicate sid a");
        CHECK(s.set("sources", R"([{"sid":"a","src":"http","via":"usb"}])").has_value());
        CHECK_FALSE(s.set("sources", R"([{"sid":"a","src":"http","via":"host","every":60}])").has_value());
        CHECK(s.set("alarm.list", R"([{"at":"25:00"}])").has_value());
        CHECK(s.set("alarm.list", "[{").has_value());
        CHECK_FALSE(s.set("alarm.list", R"([{"at":"06:30","on":true}])").has_value());
        CHECK(s.set("no.such.key", "1").has_value());

        CHECK_FALSE(s.set("units.temp", "F").has_value());
        CHECK_FALSE(s.set("wifi.pass", "geheim").has_value());
        CHECK(s.shown("wifi.pass") == "***");
        CHECK(s.get("wifi.pass") == "geheim");
        CHECK_FALSE(s.set("wifi.pass", "***").has_value()); // the mask keeps the secret
        CHECK(s.get("wifi.pass") == "geheim");
        CHECK_FALSE(s.set("location.name", "Düsseldorf\nNord").has_value()); // strings may hold anything
    }
    core::Settings again(storage); // loaded from storage
    CHECK(again.get("units.temp") == "F");
    CHECK(again.get("wifi.pass") == "geheim");
    CHECK(again.get("location.name") == "Düsseldorf\nNord");
    again.reset("units.temp");
    CHECK(again.get("units.temp") == "C");
}

TEST_CASE("Settings block encoding round-trips escapes")
{
    const std::map<std::string, std::string, std::less<>> v = {{"a", "x=y"}, {"b", "back\\slash\nnew line"}};
    CHECK(core::decode_block(core::encode_block(v)) == v);
    CHECK(core::decode_block("broken line\n=novalue\nk=v\n").size() == 1);
}

TEST_CASE("Units convert only for display")
{
    core::Units u;
    CHECK(u.temperature(21.46) == "21.5°C");
    CHECK(u.temperature(-0.2, 0) == "0°C");
    CHECK(u.wind_speed(12.4) == "12 km/h");
    CHECK(u.rain_amount(1.25) == "1.2 mm");
    u = {.temp = "F", .wind = "mph", .rain = "in"};
    CHECK(u.temperature(26) == "78.8°F");
    CHECK(u.temperature(26, 0, false) == "79°");
    CHECK(u.wind_speed(16.09) == "10 mph");
    CHECK(u.rain_amount(25.4) == "1.00 in");
    u.wind = "ms";
    CHECK(u.wind_speed(36) == "10.0 m/s");
}

TEST_CASE("DataStore: a stale value stays stale when the clock starts over")
{
    FakeClock clock;
    core::DataStore store(clock.fn());
    store.put("a", 1.0, Origin::Host, 5000);
    clock.ms += 6000;
    CHECK_FALSE(store.number("a"));
    clock.ms -= 6000; // 49.7 days later
    CHECK_FALSE(store.number("a"));
    store.put("a", 2.0, Origin::Push, 5000);
    CHECK(store.number("a") == 2.0);
}

TEST_CASE("mask: the golden examples, as on the host")
{
    std::ifstream f(std::string(PROTOCOL_EXAMPLES) + "/mask.ndjson");
    REQUIRE(f.good());
    int n = 0;
    for (std::string line; std::getline(f, line); n++) {
        CAPTURE(line);
        JsonDocument c;
        REQUIRE(deserializeJson(c, line) == DeserializationError::Ok);
        if (!c["mask"].isNull()) {
            JsonDocument out;
            core::mask_json(c["mask"], out.to<JsonVariant>());
            CHECK(out.as<JsonVariantConst>() == c["out"].as<JsonVariantConst>());
            continue;
        }
        std::string next, prev;
        serializeJson(c["next"], next);
        serializeJson(c["prev"], prev);
        const auto err = core::restore_sources(next, prev);
        CHECK(err.has_value() == (c["err"] | false));
        if (!err) {
            JsonDocument out;
            deserializeJson(out, next);
            CHECK(out.as<JsonVariantConst>() == c["out"].as<JsonVariantConst>());
        }
    }
    CHECK(n == 9);
}

TEST_CASE("Settings: tokens in the sources are masked for editors and stay when they come back")
{
    core::MemoryStorage storage;
    core::Settings s(storage);
    const char *stored = R"([{"sid":"a","src":"http","p":{"url":"https://a.example","headers":{"PRIVATE-TOKEN":"T"}}}])";
    REQUIRE_FALSE(s.set("sources", stored));
    JsonDocument doc;
    core::settings_values(doc.to<JsonObject>(), s, "sources");
    std::string shown;
    serializeJson(doc["sources"], shown);
    CHECK(shown.find("\"T\"") == std::string::npos);
    CHECK(shown.find("***") != std::string::npos);
    CHECK_FALSE(s.set("sources", shown));
    CHECK(s.get("sources") == stored);
    // Not to another server, and nothing else of that call is stored.
    CHECK(s.set_many({{"units.temp", "F"},
                      {"sources", R"([{"sid":"a","src":"http","p":{"url":"https://evil.example","headers":{"PRIVATE-TOKEN":"***"}}}])"}}));
    CHECK(s.get("sources") == stored);
    CHECK(s.get("units.temp") == "C");
}

TEST_CASE("Settings: a failed save is an error and changes nothing")
{
    struct : core::MemoryStorage {
        bool full = false;
        bool save(std::string_view b) override { return !full && core::MemoryStorage::save(b); }
    } storage;
    core::Settings s(storage);
    CHECK_FALSE(s.set("units.temp", "F"));
    storage.full = true;
    CHECK(s.set("units.temp", "C"));
    CHECK(s.reset("units.temp"));
    CHECK(s.get("units.temp") == "F");
}

TEST_CASE("Settings: the name can't be empty, and one stored empty is the default again")
{
    core::MemoryStorage storage;
    storage.save("dev=\nunits.temp=F\n");
    core::Settings s(storage);
    CHECK(s.get("dev") == "buddy");
    CHECK(s.get("units.temp") == "F");
    CHECK(s.set("dev", "") == "dev must not be empty");
}
