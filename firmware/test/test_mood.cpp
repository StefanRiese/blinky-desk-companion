// MoodEngine, backlight and sound (levels, reactions, beeps), and how the app uses them.
#include <doctest/doctest.h>

#include <chrono>
#include <cmath>
#include <numbers>
#include <thread>
#include <vector>

#include "app_core/backlight.h"
#include "app_core/sound.h"
#include "fixture.h"
#include "mood/mood_engine.h"

namespace {

std::tm at(int hour)
{
    std::tm t{};
    t.tm_hour = hour;
    return t;
}

struct Engine {
    uint32_t ms = 1000;
    core::MemoryStorage storage;
    core::Settings settings{storage};
    core::DataStore store{[this] { return ms; }};
    mood::MoodEngine engine{settings, store};

    mood::Mood eval(mood::Context ctx = {}) { return engine.evaluate(ctx, ms); }
};

} // namespace

TEST_CASE("MoodEngine: without mood.ambient only reactions, alarms and hosts change the eyes")
{
    Engine e;
    e.store.put("weather.now.code", 0.0, core::Origin::Host, 60000);
    e.store.put("weather.now.is_day", 1.0, core::Origin::Host, 60000);
    e.store.put("indoor.temp", 30.0, core::Origin::Local, 60000);
    mood::Context ctx;
    ctx.host_lost = true;
    const std::tm night = at(23);
    ctx.local = &night;
    CHECK(e.eval(ctx) == mood::Mood{"sleepy", "night"}); // mood.night is on by default
    e.settings.set("mood.night", "false");
    CHECK(e.eval(ctx) == mood::Mood{"neutral", "idle"}); // sunny, hot, night, link lost: all ignored
    e.engine.react("happy", "boop", 1500, e.ms);
    CHECK(e.eval(ctx) == mood::Mood{"happy", "boop"});
    e.ms += 1500;
    CHECK(e.eval(ctx).name == "neutral");
    ctx.alarm_ringing = true;
    CHECK(e.eval(ctx) == mood::Mood{"surprised", "alarm"});
    ctx.alarm_ringing = false;
    e.engine.set_override("love", 5000, e.ms);
    CHECK(e.eval(ctx) == mood::Mood{"love", "host"});
}

TEST_CASE("MoodEngine: the first matching rule wins")
{
    Engine e;
    e.settings.set("mood.ambient", "true");
    CHECK(e.eval() == mood::Mood{"neutral", "idle"});

    e.store.put("weather.now.code", 0.0, core::Origin::Host, 60000);
    e.store.put("weather.now.is_day", 1.0, core::Origin::Host, 60000);
    CHECK(e.eval() == mood::Mood{"happy", "sunny"});
    e.store.put("weather.now.is_day", 0.0, core::Origin::Host, 60000);
    CHECK(e.eval().name == "neutral"); // clear, but night outside

    mood::Context ctx;
    ctx.host_lost = true;
    CHECK(e.eval(ctx) == mood::Mood{"sad", "host link lost"});
    const std::tm night = at(23);
    ctx.local = &night;
    CHECK(e.eval(ctx) == mood::Mood{"sleepy", "night"});
    e.settings.set("mood.night", "false");
    CHECK(e.eval(ctx) == mood::Mood{"sad", "host link lost"}); // night off, the next rule
    e.settings.set("mood.night", "true");

    e.store.put("weather.now.code", 61.0, core::Origin::Host, 60000);
    CHECK(e.eval(ctx) == mood::Mood{"sad", "rain outside"});
    e.store.put("weather.now.code", 73.0, core::Origin::Host, 60000);
    CHECK(e.eval(ctx) == mood::Mood{"cold", "snow outside"});

    e.store.put("indoor.noise", 74.0, core::Origin::Local, 10000);
    CHECK(e.eval(ctx) == mood::Mood{"angry", "too loud (74 dB)"});
    e.settings.set("sound.enabled", "false");
    CHECK(e.eval(ctx).name == "cold");
    e.settings.set("sound.enabled", "true");

    e.store.put("indoor.hum", 25.0, core::Origin::Local, 60000);
    CHECK(e.eval(ctx) == mood::Mood{"dry", "humidity 25 %"});
    e.store.put("indoor.temp", 17.2, core::Origin::Local, 60000);
    CHECK(e.eval(ctx) == mood::Mood{"cold", "indoor 17.2°C"});
    e.settings.set("units.temp", "F");
    e.store.put("indoor.temp", 27.0, core::Origin::Local, 60000);
    CHECK(e.eval(ctx) == mood::Mood{"hot", "indoor 80.6°F"});

    e.engine.set_override("love", 5000, e.ms);
    CHECK(e.eval(ctx) == mood::Mood{"love", "host"});
    ctx.countdown_ringing = true;
    CHECK(e.eval(ctx) == mood::Mood{"surprised", "countdown done"});
    ctx.alarm_ringing = true;
    CHECK(e.eval(ctx) == mood::Mood{"surprised", "alarm"});
    e.engine.react("dizzy", "shaken", 3000, e.ms);
    CHECK(e.eval(ctx) == mood::Mood{"dizzy", "shaken"});

    // Reactions and overrides run out; stale data no longer counts.
    e.ms += 3000;
    CHECK(e.eval(ctx).reason == "alarm");
    ctx = {};
    CHECK(e.eval(ctx).reason == "host");
    e.ms += 2000;
    CHECK(e.eval(ctx).name == "hot");
    e.ms += 60000;
    CHECK(e.eval(ctx) == mood::Mood{"neutral", "idle"});
}

TEST_CASE("backlight: day, night, dimmed")
{
    core::MemoryStorage storage;
    core::Settings s(storage);
    const std::tm day = at(12), late = at(23), early = at(6), morning = at(7);
    CHECK(core::backlight(s, nullptr, 0) == core::BacklightLevel{200, "day"}); // clock not set
    CHECK(core::backlight(s, &day, 59999) == core::BacklightLevel{200, "day"});
    CHECK(core::backlight(s, &day, 60000) == core::BacklightLevel{80, "dim_day"});
    CHECK(core::backlight(s, &late, 0) == core::BacklightLevel{40, "night"});
    CHECK(core::backlight(s, &early, 60000) == core::BacklightLevel{10, "dim_night"});
    CHECK_FALSE(core::is_night(s, morning));
    s.set("ui.dim_after", "0"); // never dims
    CHECK(core::backlight(s, &day, 3600000).mode == "day");
    s.set("ui.night_from", "1"); // night within one day: 01–07
    CHECK(core::is_night(s, early));
    CHECK_FALSE(core::is_night(s, late));
}

TEST_CASE("app: the backlight dims without touches and wakes on one")
{
    AppFixture f;
    f.settings.set("ui.dim_after", "1");
    REQUIRE(f.backlight == std::vector<int>{200});
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    f.app->tick();
    CHECK(f.backlight.back() == 80);
    f.screen.touch(206, 206, true);
    f.screen.touch(206, 206, false);
    CHECK(f.backlight.back() == 200);
    CHECK(f.app->backlight() == 200);
}

TEST_CASE("SoundLevel: startle, voices, too loud, baseline")
{
    core::SoundLevel s;
    uint32_t t = 0;
    auto feed = [&](double db, int n) {
        std::vector<core::SoundLevel::Event> ev;
        for (int i = 0; i < n; i++, t += core::SoundLevel::kTickMs) {
            if (auto e = s.add(db, t, 80); e != core::SoundLevel::Event::None) {
                ev.push_back(e);
            }
        }
        return ev;
    };
    CHECK(feed(40, 100).empty()); // a quiet room
    CHECK(s.base() == doctest::Approx(40));

    using E = core::SoundLevel::Event;
    CHECK(feed(92, 1) == std::vector<E>{E::Loud}); // a clap
    CHECK(feed(92, 1).empty());                    // cooling down
    feed(40, 40);
    CHECK(feed(54, 7).empty()); // voices, but only for 0.7 s
    CHECK(feed(54, 3) == std::vector<E>{E::Voices});

    // Lasting noise: the average climbs, the room level follows within a few minutes.
    feed(75, 600);
    CHECK(s.average() > 70);
    feed(75, 1800);
    CHECK(s.base() > 70);
    CHECK(feed(92, 1).empty()); // not 20 dB above the (now loud) room
}

TEST_CASE("sound: dB from samples, beeps")
{
    std::vector<int16_t> sine(1600);
    for (size_t i = 0; i < sine.size(); i++) { // half scale 1 kHz at 16 kHz, plus a DC offset
        sine[i] = static_cast<int16_t>(32767.0 / 2 * std::sin(2 * std::numbers::pi * 1000 * i / 16000.0) + 100);
    }
    CHECK(core::level_db(sine) == doctest::Approx(120 - 6 - 3).epsilon(0.01)); // half scale RMS
    CHECK(core::level_db(std::vector<int16_t>(100, 5)) == 0);

    CHECK(core::tone_hz(core::Tune::Alarm, 0) == 880);
    CHECK(core::tone_hz(core::Tune::Alarm, 200) == 0);
    CHECK(core::tone_hz(core::Tune::Alarm, 1300) == 880); // repeats
    CHECK(core::tone_hz(core::Tune::Countdown, 450) == 1319);
    CHECK(core::tone_hz(core::Tune::None, 0) == 0);

    std::vector<int16_t> out(16000); // one second of the alarm at 16 kHz
    core::synth(core::Tune::Alarm, 0, 16000, 0.5, out);
    CHECK(out[0] == 0);                       // fades in
    CHECK(out[16 * 200 + 10] == 0);           // the pause
    int peak = 0;
    for (size_t i = 16 * 20; i < 16 * 140; i++) {
        peak = std::max(peak, std::abs(int{out[i]}));
    }
    CHECK(peak == doctest::Approx(0.5 * 32767.0).epsilon(0.01));
}

TEST_CASE("speaker_level: sound.volume to the synth's volume")
{
    CHECK(core::speaker_level(0) == 0.0);
    CHECK(core::speaker_level(50) == doctest::Approx(0.25)); // the level before the setting
    CHECK(core::speaker_level(100) == 1.0);
    CHECK(core::speaker_level(150) == 1.0);
    CHECK(core::speaker_level(-5) == 0.0);
}

TEST_CASE("MoodEngine: a mood that is over doesn't come back 25 days later")
{
    Engine e;
    e.engine.react("happy", "boop", 1500, e.ms);
    e.engine.set_override("sad", 5000, e.ms);
    CHECK(e.eval().name == "happy");
    e.ms += 6000;
    CHECK(e.eval().name == "neutral");
    e.ms += 26u * 86'400'000u;
    CHECK(e.eval().name == "neutral");
}
