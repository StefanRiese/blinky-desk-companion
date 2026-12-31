// Blinky firmware entry point: settings, data store, board, clock, sensors, WiFi, host links
// (USB, TCP), the SourceRouter, speaker and microphone, and the UI (with the MoodEngine).
#include <atomic>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <string>
#include <sys/time.h>
#include <vector>

#include "app_core/data_store.h"
#include "app_core/device_fetcher.h"
#include "app_core/host_link.h"
#include "app_core/improv.h"
#include "app_core/ota.h"
#include "app_core/settings.h"
#include "app_core/settings_nvs.h"
#include "app_core/sound.h"
#include "app_core/source_router.h"
#include "app_core/status.h"
#include "app_core/time_zone.h"
#include "audio/audio.h"
#include "board.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl_private.h" // the display's performance numbers (ui.fps log)
#include "net/net.h"
#include "sensors/sensors.h"
#include "serial_link/serial_link.h"
#include "tcp_link/tcp_link.h"
#include "ui/app.h"
#include "ui/fonts.h"

static const char *TAG = "main";

namespace {

// Internal RAM during start: heap_mark logs it after each start step, the heap watcher logs
// each new low in the first minute, and failed allocations are counted. The lows are
// measured per step: heap_mark restarts ESP-IDF's local minimum. The cumulative minimum is
// useless here: the reserved DMA/internal pool reports a minimum of 0 before app_main, so
// it is 63 KB too low from the start (TODO.md).
const char *const kHeapTag = "heap";
std::atomic<unsigned> g_heap_step{0}; // counts heap_mark calls, so the watcher starts anew

void heap_mark(const char *step)
{
    ESP_LOGI(kHeapTag, "%-8s internal %3u KB free, %3u KB low during the step, %3u KB largest block; PSRAM %u KB free",
             step, heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >> 10,
             heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) >> 10,
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >> 10,
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM) >> 10);
    heap_caps_monitor_local_minimum_free_size_stop(); // fails harmlessly before the first start
    heap_caps_monitor_local_minimum_free_size_start();
    ++g_heap_step;
}

// A failed allocation is only recorded here (logging could allocate itself); the watcher and
// the LVGL task's poll report it.
std::atomic<unsigned> g_alloc_failures{0};
std::atomic<size_t> g_alloc_failed_size{0};
std::atomic<uint32_t> g_alloc_failed_caps{0};
std::atomic<const char *> g_alloc_failed_in{nullptr};
unsigned g_alloc_failures_told = 0; // only touched by report_alloc_failures

void alloc_failed(size_t size, uint32_t caps, const char *function)
{
    g_alloc_failed_size = size;
    g_alloc_failed_caps = caps;
    g_alloc_failed_in = function;
    ++g_alloc_failures;
}

void report_alloc_failures()
{
    static std::atomic_flag busy; // clear at start (C++20); the watcher and the LVGL task both call it
    if (busy.test_and_set()) {
        return;
    }
    if (const unsigned n = g_alloc_failures; n != g_alloc_failures_told) {
        const char *in = g_alloc_failed_in;
        ESP_LOGW(kHeapTag, "%u allocation(s) failed, the last: %u bytes, caps 0x%x, in %s", n - g_alloc_failures_told,
                 static_cast<unsigned>(g_alloc_failed_size.load()), static_cast<unsigned>(g_alloc_failed_caps.load()),
                 in != nullptr ? in : "?");
        g_alloc_failures_told = n;
    }
    busy.clear();
}

// log_stacks logs how much of each task's stack was never used (its high-water mark), to
// size the stacks: they take internal RAM.
void log_stacks()
{
    std::string out;
    for (const char *name : {"taskLVGL", "net", "httpd", "tcp_link", "usb_link", "sensors", "speaker", "mic",
                             "sys_evt", "tiT", "mdns", "esp_timer", "main"}) {
        if (TaskHandle_t t = xTaskGetHandle(name)) {
            out += std::string(out.empty() ? "" : ", ") + name + " " + std::to_string(uxTaskGetStackHighWaterMark(t));
        }
    }
    ESP_LOGI(kHeapTag, "stack never used (bytes): %s", out.c_str());
}

// heap_watcher samples the lowest free internal RAM every 50 ms for the first minute and logs
// each new low within a step (2 KB or more below the last one, or below the free RAM at the
// step's start) with the time since boot, so the boot log shows what ran when it dropped.
// Its own 4 KB stack counts in the figures until it ends.
void heap_watcher(void *)
{
    unsigned step = ~0u;
    size_t low = 0;
    for (int i = 0; i < 60'000 / 50; ++i) {
        vTaskDelay(pdMS_TO_TICKS(50));
        report_alloc_failures();
        if (const unsigned s = g_heap_step; s != step) {
            step = s;
            low = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        }
        const size_t min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
        if (min + 2048 <= low) {
            low = min;
            ESP_LOGI(kHeapTag, "new low at %lu ms: %u KB internal free at least, %u KB now, %u KB largest block",
                     static_cast<unsigned long>(esp_timer_get_time() / 1000), static_cast<unsigned>(min >> 10),
                     heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >> 10,
                     heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >> 10);
        }
    }
    heap_mark("1 min");
    log_stacks();
    vTaskDelete(nullptr);
}

uint32_t now_ms()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

void mark_valid(); // below, with the rest of the update check

// local_time returns the local time once the clock is set (from the RTC, NTP or a host).
// Before that the system time starts at 1970.
bool local_time(std::tm &t)
{
    const std::time_t now = std::time(nullptr);
    if (now < 1700000000) { // before November 2023: not set
        return false;
    }
    return localtime_r(&now, &t) != nullptr;
}

void apply_time_zone(const core::Settings &settings)
{
    const std::string iana = settings.get("location.tz");
    const auto rule = core::posix_tz(iana);
    if (!rule) {
        ESP_LOGW(TAG, "time zone %s not in the table yet, using UTC", iana.c_str());
    }
    setenv("TZ", std::string(rule.value_or("UTC0")).c_str(), 1);
    tzset();
}

bool starts_with(const std::string &s, const char *prefix)
{
    return s.rfind(prefix, 0) == 0;
}

// Blinky holds everything that lives as long as the firmware. The host links, the router
// and the UI belong to the LVGL task; the fetcher runs in the network task.
struct Blinky {
    core::NvsStorage storage;
    core::Settings settings{storage};
    core::DataStore store{now_ms};
    sensors::Rtc rtc;
    core::DeviceFetcher fetcher{store, now_ms,
                                {.get = net::http_get, .sync_time = net::sync_time,
                                 .set_time = [this](int64_t epoch) { set_clock(epoch); }}};
    core::HostLink usb, tcp;
    // Firmware updates from a host (OtaReceiver checks them, esp_ota_* writes them).
    esp_ota_handle_t ota_handle = 0;
    const esp_partition_t *ota_part = nullptr;
    core::OtaReceiver ota;
    std::atomic<bool> host_ota{false}; // an update through a host link runs (read by the network task)
    const core::HostLink *ota_link = nullptr; // the link the update comes over
    uint32_t ota_seen = 0;                     // its last ota message
    uint32_t ota_done_at = 0;
    bool restart_due = false; // ui.rotation or wifi.enabled needs a restart
    // The host links start at keep_at (ms): right away, or after an update once the new
    // firmware has run kKeepAfterMs and is kept (see mark_valid).
    uint32_t keep_at = 0;
    bool links_on = false;
    core::SourceRouter router{settings, {&usb, &tcp}, &fetcher};
    core::Improv improv;

    std::mutex mu;                    // the two below
    std::vector<std::string> changes; // settings saved by the web page, for the LVGL task
    std::vector<core::SoundLevel::Event> sounds; // reactions from the microphone task
    std::vector<core::Gesture> gestures;         // from the motion task (IMU)
    int web_test_sound = -1;                     // the web page's "Test" volume, -1 = none
    core::Status status;              // snapshot for the screens and the web page

    ui::App *app = nullptr; // LVGL task only
    bool tcp_was_ready = false;
    bool testing = false;
    int test_volume = 0;     // the chime of a "Test" button (LVGL task) …
    uint32_t test_until = 0; // … plays until then

    explicit Blinky(const esp_app_desc_t *app);
    void set_clock(int64_t epoch);
    core::HostLink::Hooks link_hooks(core::HostLink *self, void (*send)(std::string_view), void (*silent)());
    core::OtaReceiver::Hooks ota_hooks();
    void changed(const std::vector<std::string> &keys, const core::HostLink *from);
    void poll();
    void react(core::SoundLevel::Event ev);
    void test_sound(int volume);
    core::Status snapshot();
};

Blinky *g = nullptr;

Blinky::Blinky(const esp_app_desc_t *app)
    : usb("usb", settings, store, {.fw = app->version, .board = BOARD_NAME, .caps = {"eyes", "touch", "sht40", "wifi", "ota"}},
          link_hooks(&usb, serial_link::write, nullptr)),
      tcp("tcp", settings, store, {.fw = app->version, .board = BOARD_NAME, .caps = {"eyes", "touch", "sht40", "wifi", "ota"}},
          link_hooks(&tcp, tcp_link::write, tcp_link::reconnect)),
      ota(ota_hooks()),
      improv({.firmware = "Blinky", .version = app->version, .chip = "ESP32-S3", .name = settings.get("dev")},
             {.send = serial_link::write_bytes,
              .connect =
                  [this](const std::string &ssid, const std::string &pass) {
                      net::connect(ssid, pass, [this](bool ok) { improv.connected(ok); });
                  },
              .scan = net::scan,
              .url = net::url})
{
}

// set_clock sets the system time and the RTC from NTP or a host's epoch.
void Blinky::set_clock(int64_t epoch)
{
    const timeval tv{.tv_sec = static_cast<time_t>(epoch), .tv_usec = 0};
    settimeofday(&tv, nullptr);
    const std::time_t t = static_cast<std::time_t>(epoch);
    std::tm utc{};
    if (gmtime_r(&t, &utc) != nullptr && !rtc.write(utc)) {
        ESP_LOGW(TAG, "RTC not updated");
    }
}

core::HostLink::Hooks Blinky::link_hooks(core::HostLink *self, void (*send)(std::string_view), void (*silent)())
{
    return {.send = send,
            .set_time = [this](int64_t epoch) { set_clock(epoch); },
            .changed = [this, self](const std::vector<std::string> &keys) { changed(keys, self); },
            .routing = [this] { router.route(); },
            .silent = silent,
            .mood =
                [this](std::string_view mood, int ttl) {
                    if (app != nullptr) {
                        app->mood().set_override(mood, static_cast<uint32_t>(ttl) * 1000, lv_tick_get());
                    }
                },
            .page =
                [this](JsonVariantConst m) {
                    if (app != nullptr) {
                        app->custom_pages().handle(m, lv_tick_get());
                    }
                },
            .notify =
                [this](const core::Notification &n) {
                    if (app != nullptr) {
                        app->notify(n);
                    }
                },
            .ota =
                [this, self](JsonVariantConst m) {
                    ota_link = self;
                    ota_seen = now_ms();
                    return ota.handle(m);
                },
            .test_sound = [this](int volume) { test_sound(volume); }};
}

// test_sound plays the notification chime once at volume (%), for the editors' "Test"
// button. Saving sound.volume plays nothing.
void Blinky::test_sound(int volume)
{
    testing = true;
    test_volume = volume;
    test_until = now_ms() + 400;
}

// ota_hooks write an update to the other app partition. Sequential writes erase each
// sector just before it is written, so begin doesn't block the UI while it erases.
core::OtaReceiver::Hooks Blinky::ota_hooks()
{
    auto failed = [](const char *what, esp_err_t e) { return std::string(what) + ": " + esp_err_to_name(e); };
    return {.begin =
                [this, failed](size_t size) -> std::optional<std::string> {
                    // Claim first, then look: the Updater sets Installing first and then
                    // checks host_ota, so at most one of the two goes ahead.
                    host_ota = true;
                    auto give_up = [this](std::string why) -> std::optional<std::string> {
                        host_ota = false;
                        return why;
                    };
                    if (net::update_info().state == core::Updater::State::Installing) {
                        return give_up("an update over WiFi is being installed");
                    }
                    ota_part = esp_ota_get_next_update_partition(nullptr);
                    if (ota_part == nullptr) {
                        return give_up("no partition for updates");
                    }
                    if (size > ota_part->size) {
                        return give_up("the image is larger than the app partition");
                    }
                    if (esp_err_t e = esp_ota_begin(ota_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle); e != ESP_OK) {
                        return give_up(failed("esp_ota_begin", e));
                    }
                    ESP_LOGI(TAG, "update: %u bytes to %s", static_cast<unsigned>(size), ota_part->label);
                    return std::nullopt;
                },
            .write = [this, failed](const uint8_t *data, size_t len) -> std::optional<std::string> {
                if (esp_err_t e = esp_ota_write(ota_handle, data, len); e != ESP_OK) {
                    return failed("esp_ota_write", e);
                }
                return std::nullopt;
            },
            .finish = [this, failed]() -> std::optional<std::string> {
                host_ota = false;
                if (esp_err_t e = esp_ota_end(ota_handle); e != ESP_OK) {
                    return failed("the image is not valid", e);
                }
                if (esp_err_t e = esp_ota_set_boot_partition(ota_part); e != ESP_OK) {
                    return failed("esp_ota_set_boot_partition", e);
                }
                ESP_LOGI(TAG, "update: ready, %s boots next", ota_part->label);
                return std::nullopt;
            },
            .abort =
                [this] {
                    host_ota = false;
                    esp_ota_abort(ota_handle);
                }};
}

// log_fps logs LVGL's performance numbers every 5 s while ui.fps is on, so the frame time
// can be read over USB (buddy-ctl monitor) without looking at the screen.
void log_fps(lv_observer_t *observer, lv_subject_t *subject)
{
    static uint32_t n = 0;
    const auto *settings = static_cast<const core::Settings *>(lv_observer_get_user_data(observer));
    const auto *p = static_cast<const lv_sysmon_perf_info_t *>(lv_subject_get_pointer(subject));
    if (p == nullptr || ++n % 5 != 0 || !settings->flag("ui.fps")) {
        return;
    }
    ESP_LOGI(TAG, "fps %u, cpu %u%%, refresh %u ms, render %u ms, flush %u ms",
             static_cast<unsigned>(p->calculated.fps), static_cast<unsigned>(p->calculated.cpu),
             static_cast<unsigned>(p->calculated.refr_avg_time), static_cast<unsigned>(p->calculated.render_avg_time),
             static_cast<unsigned>(p->calculated.flush_avg_time));
}

// show_fps shows LVGL's frame rate and CPU counter at the bottom of the screen (ui.fps, for
// measuring the rendering) and logs them. Call it in the LVGL task.
void show_fps(const core::Settings &settings)
{
    if (settings.get("ui.fps") == "true") {
        lv_display_t *d = board_display();
        lv_sysmon_show_performance(d);
        if (d->perf_label != nullptr) {
            lv_obj_set_style_text_font(d->perf_label, ui::font::small(), 0); // LVGL's default is tiny
        }
        static bool logging = false; // LVGL creates the monitor with the display; observe it once
        if (!logging && d->perf_sysmon_backend.subject != nullptr) {
            logging = true;
            lv_subject_add_observer(d->perf_sysmon_backend.subject, log_fps, const_cast<core::Settings *>(&settings));
        }
    } else {
        lv_sysmon_hide_performance(board_display());
    }
}

// changed applies settings saved by a host, the setup page or the web page (from: the link
// they came over; it re-introduces itself already).
void Blinky::changed(const std::vector<std::string> &keys, const core::HostLink *from)
{
    bool route = false, relink = false, wifi = false, tcp_target = false;
    for (const auto &k : keys) {
        route = route || k == "sources" || starts_with(k, "location.");
        relink = relink || k == "dev" || k == "link.token";
        wifi = wifi || starts_with(k, "wifi.");
        if (k == "ui.rotation" && !board_set_rotation(std::atoi(settings.get("ui.rotation").c_str()))) {
            ESP_LOGI(TAG, "ui.rotation: restarting to turn the picture");
            restart_due = true; // in the LVGL task; the answer goes out first
        }
        if (k == "wifi.enabled") {
            ESP_LOGI(TAG, "wifi.enabled: restarting");
            restart_due = true; // WiFi is set up (or left out) only at start
        }
        if (k == "ui.fps") {
            show_fps(settings);
        }
        tcp_target = tcp_target || k == "link.tcp_host";
        if (k == "location.tz") {
            apply_time_zone(settings);
        }
    }
    const uint32_t now = now_ms();
    if (relink && from != &usb) {
        usb.relink(now);
    }
    if (tcp_target || (relink && from != &tcp)) {
        tcp_link::reconnect(); // a new connection says hello with the new name and token
    }
    if (wifi) {
        net::reconnect();
    }
    if (route) {
        router.route();
    }
}

core::Status Blinky::snapshot()
{
    core::Status s;
    const net::State w = net::state();
    s.wifi = w.wifi;
    s.wifi_text = w.text;
    s.usb = {.up = usb.ready(), .text = core::describe(usb)};
    s.tcp = {.up = tcp.ready(), .text = tcp.state() == core::HostLink::State::Off ? tcp_link::text()
                                                                                  : core::describe(tcp)};
    s.sources = router.status();
    // A TCP host that was there and is gone makes the eyes sad (unplugging USB doesn't).
    tcp_was_ready = (tcp_was_ready || tcp.ready()) && !settings.get("link.tcp_host").empty();
    s.host_lost = tcp_was_ready && !tcp.ready();
    s.battery = board_battery(&s.charging);
    s.update = net::update_info();
    return s;
}

// poll runs in the LVGL task every 20 ms: links, settings from the web page, internet state.
void Blinky::poll()
{
    const uint32_t now = now_ms();
    std::vector<std::string> keys;
    std::vector<core::SoundLevel::Event> heard;
    std::vector<core::Gesture> moved;
    int web_test = -1;
    {
        std::lock_guard lock(mu);
        keys.swap(changes);
        heard.swap(sounds);
        moved.swap(gestures);
        std::swap(web_test, web_test_sound);
    }
    if (web_test >= 0) {
        test_sound(web_test);
    }
    if (!keys.empty()) {
        changed(keys, nullptr);
    }
    for (const auto ev : heard) {
        react(ev);
    }
    if (app != nullptr) {
        for (const core::Gesture gst : moved) {
            app->gesture(gst);
        }
    }
    if (!links_on && static_cast<int32_t>(now - keep_at) >= 0) {
        mark_valid(); // before the first hello, which tells a host the update is kept
        links_on = true;
    }
    if (links_on) {
        serial_link::poll(usb, now);
        tcp_link::poll(tcp, now);
    }
    // A host update whose link went away, or that got no message for 30 s, is cancelled;
    // otherwise host_ota would block updates over WiFi until the next restart.
    if (ota.active() && (ota_link == nullptr || !ota_link->ready() || static_cast<int32_t>(now - ota_seen) > 30'000)) {
        ESP_LOGW(TAG, "update: cancelled, the host went away");
        ota.cancel();
    }
    if (ota.finished() || restart_due) { // restart once the host has its answer
        if (ota_done_at == 0) {
            ota_done_at = now;
        } else if (now - ota_done_at > 500) {
            esp_restart();
        }
    }
    const std::string web = net::url();
    usb.set_web(web, now);
    tcp.set_web(web, now);
    router.set_device_net(net::internet());
    if (app != nullptr) {
        // Forgotten once it is over: 25 days later the comparison would turn around.
        testing = testing && static_cast<int32_t>(test_until - now) > 0;
        if (testing) {
            audio::play(core::Tune::Notify, test_volume);
        } else {
            audio::play(app->tune(), static_cast<int>(settings.number("sound.volume")));
        }
    }

    static uint32_t last = 0, last_sensor = 0;
    if (now - last_sensor >= 60'000) { // the device's readings to the hosts, once a minute
        last_sensor = now;
        const auto temp = store.number("indoor.temp"), hum = store.number("indoor.hum"),
                   noise = store.number("indoor.noise");
        usb.send_sensor(temp, hum, noise);
        tcp.send_sensor(temp, hum, noise);
    }
    if (now - last >= 1000) {
        last = now;
        // The location found by IP address, while location.auto is on: checked only when the
        // store got something new (the lookup itself runs in the fetcher or on a host).
        static uint32_t seen = 0;
        std::vector<std::pair<std::string, std::string>> found;
        if (store.version() != seen) {
            seen = store.version();
            found = core::auto_location(settings, store);
        }
        if (!found.empty()) {
            if (auto err = settings.set_many(found)) {
                ESP_LOGW(TAG, "location not saved: %s", err->c_str());
            } else {
                ESP_LOGI(TAG, "location by IP address: %s", settings.get("location.name").c_str());
                std::vector<std::string> keys;
                for (const auto &kv : found) {
                    keys.push_back(kv.first);
                }
                changed(keys, nullptr);
            }
        }
        report_alloc_failures();
        core::Status s = snapshot();
        std::lock_guard lock(mu);
        status = std::move(s);
    }
}

// react shows what the microphone heard on the eyes; a loud noise is reported to the hosts.
void Blinky::react(core::SoundLevel::Event ev)
{
    if (app == nullptr) {
        return;
    }
    if (ev == core::SoundLevel::Event::Loud) {
        app->mood().react("surprised", "loud noise", 1500, lv_tick_get());
        usb.send_event("sound", "loud");
        tcp.send_event("sound", "loud");
    } else if (ev == core::SoundLevel::Event::Voices) {
        app->mood().react("curious", "hears voices", 2000, lv_tick_get());
    }
}

// After an update the new app waits for verification until it marks itself valid; any
// reset before that makes the bootloader go back to the previous app. A crash resets by
// itself, and so does a busy loop (the task watchdog panics); a deadlock doesn't, so a
// deadline restarts an app that hasn't marked itself valid in time. The new app is kept
// only after kKeepAfterMs, so one that crashes at its first HTTPS fetch or update check
// still goes back.
constexpr uint32_t kKeepAfterMs = 30'000;
constexpr uint64_t kVerifyWithinUs = 60ull * 1000 * 1000;
esp_timer_handle_t verify_deadline = nullptr;

// arm_verify_deadline returns true on the first start after an update.
bool arm_verify_deadline()
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) {
        return false; // a normal start, not the first one after an update
    }
    const esp_timer_create_args_t args = {.callback =
                                              [](void *) {
                                                  ESP_LOGE(TAG, "new firmware not up within %u s: restarting, the "
                                                                "bootloader goes back to the previous one",
                                                           static_cast<unsigned>(kVerifyWithinUs / 1000000));
                                                  esp_restart();
                                              },
                                          .arg = nullptr,
                                          .dispatch_method = ESP_TIMER_TASK,
                                          .name = "verify",
                                          .skip_unhandled_events = false};
    if (esp_timer_create(&args, &verify_deadline) == ESP_OK) {
        esp_timer_start_once(verify_deadline, kVerifyWithinUs);
        ESP_LOGI(TAG, "first start after an update: kept after %u s, the host links start then",
                 static_cast<unsigned>(kKeepAfterMs / 1000));
    }
    return true;
}

// mark_valid keeps this firmware. It runs before the host links start, so a host that
// gets a hello with the new firmware version knows the update has been kept.
void mark_valid()
{
    if (verify_deadline != nullptr) {
        ESP_LOGI(TAG, "new firmware kept");
        esp_timer_stop(verify_deadline);
        esp_timer_delete(verify_deadline);
        verify_deadline = nullptr;
    }
    esp_ota_mark_app_valid_cancel_rollback();
}

void link_timer(lv_timer_t *)
{
    g->poll();
}

core::Status status()
{
    std::lock_guard lock(g->mu);
    return g->status;
}

} // namespace

extern "C" void app_main(void)
{
    const esp_app_desc_t *app = esp_app_get_description();
    ESP_LOGI(TAG, "Blinky %s starting", app->version);
    const bool after_update = arm_verify_deadline();
    net::log_crash();
    heap_caps_register_failed_alloc_callback(alloc_failed);
    heap_caps_print_heap_info(MALLOC_CAP_INTERNAL); // per region: where the minimum is low already
    heap_mark("start");
    xTaskCreate(heap_watcher, "heap_watch", 4096, nullptr, 1, nullptr);

    if (!core::NvsStorage::init()) {
        ESP_LOGE(TAG, "NVS not available; settings will not be saved");
    }
    g = new Blinky(app);
    apply_time_zone(g->settings);
    heap_mark("settings");

    ESP_ERROR_CHECK(board_init(std::atoi(g->settings.get("ui.rotation").c_str())));
    heap_mark("board");

    if (g->rtc.init(board_i2c_bus())) {
        g->rtc.restore_system_time();
    }
    sensors::start(board_i2c_bus(), g->store, g->settings, [](core::Gesture gst) {
        std::lock_guard lock(g->mu);
        g->gestures.push_back(gst);
    });
    heap_mark("sensors");

    // Host link over USB (buddy-link or the setup page, plus Improv Serial from the flasher).
    serial_link::on_bytes([](std::string_view bytes) { g->improv.feed(bytes); });
    serial_link::start();
    heap_mark("usb");

    // WiFi, the web page and fetching on the device; then the host link over TCP.
    net::start(g->settings, g->fetcher,
               {.changed =
                    [](const std::vector<std::string> &keys) {
                        std::lock_guard lock(g->mu);
                        g->changes.insert(g->changes.end(), keys.begin(), keys.end());
                    },
                .status = status,
                .test_sound =
                    [](int volume) {
                        std::lock_guard lock(g->mu);
                        g->web_test_sound = volume;
                    },
                .fw = app->version,
                .board = BOARD_NAME,
                .ota_busy = [] { return g->host_ota.load(); }});
    heap_mark("wifi");
    tcp_link::start(g->settings);
    heap_mark("tcp");
    audio::start(g->store, g->settings, [](core::SoundLevel::Event ev) {
        std::lock_guard lock(g->mu);
        g->sounds.push_back(ev);
    });
    heap_mark("audio");

    // The links and the router run in the LVGL task, like the UI, so results and settings
    // changes never race with drawing.
    if (board_lvgl_lock(0)) {
        board_set_rotation(std::atoi(g->settings.get("ui.rotation").c_str()));
        show_fps(g->settings);
        g->router.route();
        {
            core::Status s = g->snapshot();
            std::lock_guard lock(g->mu); // the web server may already ask for it
            g->status = std::move(s);
        }
        g->app = ui::App::create({.version = app->version,
                                .board = BOARD_NAME,
                                .seed = esp_random(),
                                .store = &g->store,
                                .settings = &g->settings,
                                .local_time = local_time,
                                .status = status,
                                .backlight = [](int level) { board_set_backlight(static_cast<uint8_t>(level)); },
                                .event =
                                    [](std::string_view kind, std::string_view name, std::string_view state) {
                                        g->usb.send_event(kind, name, state);
                                        g->tcp.send_event(kind, name, state);
                                    }});
        // poll() keeps this firmware and starts the host links: now, or after an update
        // once it has run kKeepAfterMs (until then a reset goes back to the previous one).
        g->keep_at = now_ms() + (after_update ? kKeepAfterMs : 0);
        lv_timer_create(link_timer, 20, nullptr);
        board_lvgl_unlock();
    }
    heap_mark("ui");
    ESP_LOGI(TAG, "UI running (reset reason %d); free: %u KB internal (largest block %u KB), %u KB PSRAM",
             static_cast<int>(esp_reset_reason()), heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >> 10,
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >> 10, heap_caps_get_free_size(MALLOC_CAP_SPIRAM) >> 10);
}
