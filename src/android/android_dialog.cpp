// Android pair / connect implementation called from the in-app panel.

#ifdef ENABLE_ANDROID

#include <opm/app.h>
#include <opm/android/scrcpy_util.h>
#include <opm/android/setup_hint.h>
#include <opm/settings.h>
#include <opm/usage_log.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <iostream>
#include <iterator>
#include <mutex>
#include <set>
#include <thread>

namespace opm {

namespace {
// Each scrcpy session needs a unique 127.0.0.1:<port> for its reverse
// tunnel. Walk forward from the default base port for each new session.
uint16_t pick_local_port(const std::vector<std::unique_ptr<App::AndroidSession>>& sessions) {
    uint16_t base = 27183;
    for (uint16_t p = base; p < base + 64; ++p) {
        bool used = false;
        for (auto& s : sessions)
            if (s && s->receiver && /* receiver started? */ false) used = true;
        // We don't actually know what local_port a started receiver picked
        // without exposing it on ScrcpyReceiver, so just step the port by
        // the live-session count. With <64 simultaneous Androids in flight
        // this is collision-free for any realistic workload.
        (void)used;
        return (uint16_t)(base + sessions.size());
    }
    return base;
}
} // namespace

// USB serials are plain (e.g. "fc7639210013"); wireless ones are "ip:port"
// or an mDNS name ("adb-..."), emulators are "emulator-...".
static bool is_usb_serial(const std::string& s) {
    return s.find(':') == std::string::npos &&
           s.rfind("adb-", 0) != 0 &&
           s.rfind("emulator-", 0) != 0;
}

// Resolution / frame rate / bitrate chosen in the settings file.
static void apply_stream_settings(android::ScrcpyReceiver::Config& sc) {
    const Settings s = Settings::load();
    sc.max_size = s.android_max_size;
    sc.max_fps  = s.android_max_fps;
    sc.bit_rate = s.android_bitrate_mbps * 1'000'000;
    sc.hide_soft_keyboard = s.android_hide_soft_keyboard;
    sc.screen_off = s.android_screen_off;
    sc.audio_dup = !s.android_mute_phone;
}

void App::usb_watch_loop_() {
    // Phones handled since they were plugged in. Each one auto-connects
    // once per plug-in, so disconnecting it by hand sticks until re-plug.
    std::set<std::string> seen;
    android::AdbStuckDetector stuck;
    while (!usb_watch_stop_.load()) {
        auto devs = adb_.list_devices(5000, /*keep_unauthorized=*/true);
        std::set<std::string> attached;
        bool unauthorized = false;
        for (auto& d : devs) {
            if (!is_usb_serial(d.serial)) continue;
            if (d.state == "device") attached.insert(d.serial);
            else if (d.state.find("unauthorized") != std::string::npos) unauthorized = true;
        }
        // Windows sees the phone's adb interface but the adb server does
        // not: restart the server so the user never has to. Only with
        // auto USB on, since the restart also drops a Wi-Fi mirror.
        if (Settings::load().android_auto_usb &&
            stuck.tick(android::usb_adb_interface_present(), !attached.empty() || unauthorized)) {
            std::cout << "[Android] USB phone not listed by adb, restarting the adb server\n";
            adb_.kill_server();
            std::string out;
            for (auto& dev : devs)   // bring the Wi-Fi connections back
                if (dev.serial.find(':') != std::string::npos)
                    adb_.run({"connect", dev.serial}, &out, 10000);
            continue;
        }
        // Tell a cable user what is missing (USB debugging off, Allow not
        // tapped, iPhone needs no cable).
        {
            auto st = android::decide_setup(android::usb_ids_present(), !attached.empty(), unauthorized);
            bool mirroring = false;
            {
                std::lock_guard lk(scrcpy_mutex_);
                mirroring = !scrcpy_sessions_.empty();
            }
            if ((st.hint == android::SetupHint::DebuggingOff && mirroring) ||
                (st.hint == android::SetupHint::IPhoneCable &&
                 active_source_.load() == static_cast<int>(Source::AirPlay)))
                st = {};
            renderer_.set_setup_state(static_cast<int>(st.hint), static_cast<int>(st.brand));
        }
        // Re-read every round: the setting can be toggled while running.
        if (Settings::load().android_auto_usb) {
            for (auto it = seen.begin(); it != seen.end();)
                it = attached.count(*it) ? std::next(it) : seen.erase(it);

            for (const auto& serial : attached) {
                if (usb_watch_stop_.load()) break;
                if (!seen.insert(serial).second) continue;
                bool running = false;
                {
                    std::lock_guard lk(scrcpy_mutex_);
                    for (auto& s : scrcpy_sessions_)
                        if (s && s->serial == serial) { running = true; break; }
                }
                if (running) continue;
                std::string err;
                if (start_android_session_(serial, &err))
                    std::cout << "[Android] USB phone " << serial << " plugged in, mirroring\n";
                else
                    std::cerr << "[Android] USB auto-connect failed for " << serial << ": " << err << "\n";
            }
        }
        for (int i = 0; i < 20 && !usb_watch_stop_.load(); ++i) {
            // shortcut: polled once a second, so keys typed right after
            // switching to Termux can still be sent the old way.
            if (i % 10 == 0) refresh_terminal_front_();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

void App::refresh_terminal_front_() {
    std::string serial;
    {
        std::lock_guard lk(scrcpy_mutex_);
        if (active_source_.load() == static_cast<int>(Source::Android)) serial = active_android_serial_;
    }
    std::string out;
    if (!serial.empty())
        adb_.run({"-s", serial, "shell", "dumpsys activity activities | grep ResumedActivity"}, &out, 3000);
    terminal_front_.store(android::ignores_paste_key(android::foreground_component(out)));
}

bool App::start_android_session_(const std::string& serial,
                                 std::string* out_error) {
    auto sess = std::make_unique<AndroidSession>();
    sess->serial   = serial;
    sess->receiver = std::make_unique<android::ScrcpyReceiver>();

    // Per-session video routing: only the active source's frames reach
    // the renderer. Inactive Android sessions still decode (so a switch
    // shows the latest frame immediately) but their output is discarded.
    std::string captured = serial;
    sess->receiver->set_video_callback(
        [this, captured](media::VideoFrame frame) {
#ifdef ENABLE_MCP
            frame_tap_.offer(captured, frame);
#endif
            int expected = static_cast<int>(Source::None);
            if (active_source_.compare_exchange_strong(
                    expected, static_cast<int>(Source::Android))) {
                std::lock_guard lk(scrcpy_mutex_);
                if (active_android_serial_.empty())
                    active_android_serial_ = captured;
            }
            bool is_active = false;
            {
                std::lock_guard lk(scrcpy_mutex_);
                is_active = (active_android_serial_ == captured);
            }
            if (is_active &&
                active_source_.load() == static_cast<int>(Source::Android))
                renderer_.submit_frame(std::move(frame));
        });
    sess->receiver->set_disconnect_callback([this, captured]() {
        // Drop the session asynchronously so the receiver thread can exit
        // cleanly before its owning unique_ptr is destroyed.
        std::thread([this, captured]() { android_disconnect(captured); }).detach();
    });

    android::ScrcpyReceiver::Config sc;
    sc.device_serial   = serial;
    sc.server_jar_path = android_jar_path_;
    apply_stream_settings(sc);
    {
        std::lock_guard lk(scrcpy_mutex_);
        sc.local_port = pick_local_port(scrcpy_sessions_);
    }
    {
        // Sound needs Android 11 (API 30); playing on both sides needs 13.
        std::string out;
        adb_.run({"-s", serial, "shell", "getprop", "ro.build.version.sdk"}, &out, 5000);
        int sdk = std::atoi(out.c_str());
        sc.audio = sdk >= 30;
        if (sdk < 33) sc.audio_dup = false;
    }
    sess->receiver->set_audio_callback([this, captured](media::AudioFrame frame) {
        bool is_active = false;
        {
            std::lock_guard lk(scrcpy_mutex_);
            is_active = (active_android_serial_ == captured);
        }
        if (is_active && active_source_.load() == static_cast<int>(Source::Android))
            audio_.submit(std::move(frame));
    });
    sess->receiver->set_clipboard_callback([this, captured](const std::string& text) {
        bool is_active = false;
        {
            std::lock_guard lk(scrcpy_mutex_);
            is_active = (active_android_serial_ == captured);
        }
        if (is_active) renderer_.set_clipboard_from_phone(text);
    });
    if (!sess->receiver->start(sc, adb_)) {
        if (out_error) *out_error = "scrcpy start failed (see log).";
        return false;
    }
    // Prefer the model from `adb devices -l` (e.g. "SM_G781B") over the
    // scrcpy server's device_name (which is just the same model with a
    // hyphen instead of an underscore). Both get prettified to "SM G781B"
    // so the source-dot tooltip reads naturally.
    {
        auto pretty = [](std::string m) {
            for (auto& c : m) if (c == '_' || c == '-') c = ' ';
            return m;
        };
        std::string model;
        for (auto& d : adb_.list_devices()) {
            if (d.serial == serial && !d.model.empty()) {
                model = pretty(d.model);
                break;
            }
        }
        if (model.empty()) model = pretty(sess->receiver->device_name());
        sess->model = model;
    }
    // Device label identifies THIS phone in the usage log so concurrent or
    // back-to-back Android connections are distinguishable (serial is
    // always unique; the model name is appended for readability).
    std::string device_label = serial + (sess->model.empty() ? "" : (" " + sess->model));
    {
        std::lock_guard lk(scrcpy_mutex_);
        // Make the just-started session the active one so the user sees
        // it immediately. The previous session (if any) keeps streaming
        // in the background and is one click away on its source dot.
        active_android_serial_ = serial;
        scrcpy_sessions_.push_back(std::move(sess));
        // Remember Wi-Fi phones ("ip:port") so connect_wifi can retry them.
        if (serial.find(':') != std::string::npos &&
            std::find(wifi_history_.begin(), wifi_history_.end(), serial) == wifi_history_.end())
            wifi_history_.push_back(serial);
    }
    active_source_.store(static_cast<int>(Source::Android));
    UsageLog::log_session_start("Android", device_label);
    return true;
}

std::string App::android_pair_and_connect(const std::string& ip,
                                          const std::string& pair_port,
                                          const std::string& pin,
                                          const std::string& connect_port) {
    if (android_jar_path_.empty())
        return "scrcpy-server.jar not found in tools/";
    if (ip.empty() || pair_port.empty() || pin.size() != 6)
        return "Fill IP, port and 6-digit PIN.";

    android_drop_sessions_for_ip_(ip);

    std::string pair_addr = ip + ":" + pair_port;
    std::string msg;
    if (!adb_.pair(pair_addr, pin, &msg))
        return "Pair failed: " + msg;
    std::cout << "[App] Android paired: " << pair_addr << "\n";

    // Fast path: user supplied an explicit connect port (read off the
    // phone's main Wireless debugging screen). Skip mDNS entirely — a
    // direct `adb connect ip:port` is the most reliable on networks that
    // block multicast / IGMP / UDP-5353, which is the most common cause
    // of "Paired but device did not appear" failures.
    if (!connect_port.empty()) {
        std::string addr = ip + ":" + connect_port;
        std::string m;
        if (adb_.connect(addr, &m)) {
            std::cout << "[App] Android connect (manual): " << addr
                      << " - " << m << "\n";
            std::string err;
            if (!start_android_session_(addr, &err))
                return "Connected " + addr + " but " + err;
            return "Mirroring " + addr;
        }
        std::cerr << "[App] Android manual connect failed (" << addr
                  << "): " << m << "\n";
        return "Connect failed at " + addr +
               ". Verify the Connect port matches the value shown on the "
               "phone's Wireless debugging screen (it changes each session) "
               "and that the phone is on the same Wi-Fi.";
    }

    return android_finish_connect_(ip, pair_addr);
}

void App::android_drop_sessions_for_ip_(const std::string& ip) {
    // If a session for this exact IP is already running, tear just that
    // one down. We intentionally do NOT touch other sessions or call
    // `adb disconnect` (no-arg) — that would knock every other connected
    // phone offline.
    {
        std::lock_guard lk(scrcpy_mutex_);
        for (auto& s : scrcpy_sessions_) {
            if (s && s->serial.rfind(ip + ":", 0) == 0 && s->receiver) {
                std::cout << "[App] Replacing existing Android session for "
                          << s->serial << "\n";
                s->receiver->stop();
#ifdef ENABLE_MCP
                frame_tap_.drop(s->serial);
#endif
                adb_.disconnect(s->serial);
            }
        }
        scrcpy_sessions_.erase(
            std::remove_if(scrcpy_sessions_.begin(), scrcpy_sessions_.end(),
                [&](const std::unique_ptr<AndroidSession>& s) {
                    return s && s->serial.rfind(ip + ":", 0) == 0;
                }),
            scrcpy_sessions_.end());
    }
}

std::string App::android_finish_connect_(const std::string& ip,
                                         const std::string& pair_addr) {
    // Log adb's self-report on its mDNS subsystem so failures are
    // immediately diagnosable from the in-app log.
    {
        std::string check = adb_.mdns_check();
        if (!check.empty()) {
            std::string trimmed = check;
            while (!trimmed.empty() &&
                   (trimmed.back() == '\n' || trimmed.back() == '\r'))
                trimmed.pop_back();
            std::cout << "[App] adb mdns check: " << trimmed << "\n";
        }
    }

    // After successful pairing the Android phone advertises its
    // wireless-debug *connect* port via mDNS. The pairing port is one-shot
    // and is NOT the connect port. We need to find the connect endpoint.
    //
    // Strategy:
    //   1. Try `adb mdns services` (adb's own mDNS, often works when the
    //      system Bonjour stack is blocked by AP-isolation / IGMP snooping).
    //   2. Fall back to scanning `adb devices` for an auto-discovered entry.
    //
    // Either way poll for ~6 s before giving up.
    std::string serial;
    int last_mdns_count = -1;
    int last_devices_count = -1;
    for (int i = 0; i < 40 && serial.empty(); ++i) {
        // (1) adb mdns services — look for _adb-tls-connect._tcp. with
        // matching IP.
        auto services = adb_.mdns_services();
        if ((int)services.size() != last_mdns_count) {
            std::cout << "[App] Android mdns services: " << services.size()
                      << " entries\n";
            for (auto& s : services) {
                std::cout << "[App]   mdns: " << s.name << " | "
                          << s.type << " | " << s.ip_port << "\n";
            }
            last_mdns_count = (int)services.size();
        }
        for (auto& s : services) {
            if (s.type.find("_adb-tls-connect") == std::string::npos) continue;
            if (s.ip_port.rfind(ip + ":", 0) != 0) continue; // wrong host
            std::string m;
            if (adb_.connect(s.ip_port, &m)) {
                std::cout << "[App] Android connect via mDNS: " << s.ip_port
                          << " — " << m << "\n";
                serial = s.ip_port;
                break;
            } else {
                std::cerr << "[App] Android connect failed (" << s.ip_port
                          << "): " << m << "\n";
            }
        }
        if (!serial.empty()) break;

        // (2) adb devices — in case mDNS auto-discovery already wired up
        // a transport.
        auto devices = adb_.list_devices();
        if ((int)devices.size() != last_devices_count) {
            std::cout << "[App] Android adb devices: " << devices.size()
                      << " entries\n";
            for (auto& d : devices) {
                std::cout << "[App]   device: " << d.serial
                          << " state=" << d.state
                          << " model=" << d.model << "\n";
            }
            last_devices_count = (int)devices.size();
        }
        for (auto& d : devices) {
            if (d.serial == pair_addr) continue;       // pairing transport
            if (d.serial.rfind(ip + ":", 0) != 0) continue; // different host
            serial = d.serial;
            break;
        }
        if (serial.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    if (serial.empty())
        return "Paired but device did not appear via mDNS. "
               "Check the Wireless debugging screen for the IP & port and "
               "ensure the PC is on the same Wi-Fi (no AP isolation). "
               "See the log (press L) for the raw adb output.";

    android::ScrcpyReceiver::Config sc;
    sc.device_serial   = serial;
    sc.server_jar_path = android_jar_path_;
    apply_stream_settings(sc);
    std::string err;
    if (!start_android_session_(serial, &err))
        return err;

    return "Mirroring " + serial;
}

std::string App::android_pair_via_qr(const std::string& name,
                                     const std::string& password,
                                     std::function<bool()> cancelled) {
    if (android_jar_path_.empty())
        return "scrcpy-server.jar not found in tools/";

    // 1. Wait for the phone to scan the QR. It then advertises
    //    _adb-tls-pairing._tcp with instance name == `name`.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    std::string pair_addr;
    while (pair_addr.empty()) {
        if (cancelled && cancelled()) return "QR pairing cancelled.";
        if (std::chrono::steady_clock::now() > deadline)
            return "Timed out waiting for the phone to scan the QR code.";
        for (auto& s : adb_.mdns_services()) {
            if (s.type.find("_adb-tls-pairing") == std::string::npos) continue;
            if (s.name != name) continue;
            pair_addr = s.ip_port;
            break;
        }
        if (pair_addr.empty())
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    std::cout << "[App] Android QR scanned, pairing service at " << pair_addr << "\n";

    auto colon = pair_addr.rfind(':');
    std::string ip = colon == std::string::npos ? pair_addr : pair_addr.substr(0, colon);
    android_drop_sessions_for_ip_(ip);

    // 2. Pair with the QR password (retry: the service can appear a moment
    //    before the phone accepts connections).
    std::string msg;
    bool paired = false;
    for (int attempt = 0; attempt < 3 && !paired; ++attempt) {
        if (cancelled && cancelled()) return "QR pairing cancelled.";
        paired = adb_.pair(pair_addr, password, &msg);
        if (!paired) std::this_thread::sleep_for(std::chrono::milliseconds(700));
    }
    if (!paired) return "Pair failed: " + msg;
    std::cout << "[App] Android paired via QR: " << pair_addr << "\n";

    // 3. Connect + mirror.
    return android_finish_connect_(ip, pair_addr);
}

void App::android_send_input(const media::Renderer::AndroidInput& in) {
    using Kind = media::Renderer::AndroidInput::Kind;
    std::lock_guard lk(scrcpy_mutex_);
    android::ScrcpyReceiver* rx = nullptr;
    for (auto& s : scrcpy_sessions_)
        if (s && s->receiver && s->serial == active_android_serial_) { rx = s->receiver.get(); break; }
    if (!rx || !rx->control_ready()) return;
    switch (in.kind) {
        case Kind::Touch:     rx->send_touch(in.action, in.x, in.y, in.frame_w, in.frame_h); break;
        case Kind::Scroll:    rx->send_scroll(in.x, in.y, in.frame_w, in.frame_h, in.hscroll, in.vscroll); break;
        case Kind::Key:       rx->send_key(in.action, in.keycode, in.meta); break;
        case Kind::Text:      rx->type_keys(in.text); break;
        case Kind::Clipboard:
            if (terminal_front_.load()) rx->send_to_terminal(in.text);
            else rx->send_clipboard(in.text, /*paste=*/true);
            break;
        case Kind::SetClipboard: rx->send_clipboard(in.text, /*paste=*/false); break;
        case Kind::ScreenPower: rx->send_display_power(in.action != 0); break;
    }
}

// Files dropped on the window: APKs are installed, anything else is copied
// to the phone's Download folder. Runs on its own thread; results are toasts.
void App::android_drop_files(std::vector<std::string> paths) {
    std::string serial;
    {
        std::lock_guard lk(scrcpy_mutex_);
        if (active_source_.load() == static_cast<int>(Source::Android)) serial = active_android_serial_;
    }
    if (serial.empty()) {
        renderer_.post_toast("Drop files on an Android phone");
        return;
    }
    std::thread([this, serial, paths = std::move(paths)] {
        for (const auto& path : paths) {
            std::string name = path.substr(path.find_last_of("\\/") + 1);
            std::string lower = name;
            for (auto& c : lower) c = (char)std::tolower((unsigned char)c);
            bool apk = lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".apk") == 0;
            std::string out;
            if (apk) {
                renderer_.post_toast("Installing " + name + "...");
                int rc = adb_.run({"-s", serial, "install", "-r", path}, &out, 180000);
                if (rc == 0 && out.find("Success") != std::string::npos) {
                    renderer_.post_toast("Installed " + name);
                } else if (out.find("INSTALL_FAILED_USER_RESTRICTED") != std::string::npos) {
                    renderer_.post_toast("Turn on Install via USB in Developer options");
                } else {
                    auto f = out.find("Failure [");
                    std::string why = f != std::string::npos
                        ? out.substr(f + 9, out.find(']', f) - f - 9)
                        : (rc == -2 ? "timed out" : "see the log");
                    std::cerr << "[Drop] install " << name << " failed: " << out << "\n";
                    renderer_.post_toast("Could not install " + name + ": " + why);
                }
            } else {
                renderer_.post_toast("Sending " + name + "...");
                int rc = adb_.run({"-s", serial, "push", path, "/sdcard/Download/"}, &out, 600000);
                if (rc == 0) {
                    renderer_.post_toast("Saved to Download: " + name);
                } else {
                    std::cerr << "[Drop] push " << name << " failed: " << out << "\n";
                    renderer_.post_toast("Could not send " + name);
                }
            }
        }
    }).detach();
}

std::string App::android_connect_wifi(const std::string& addr) {
    if (android_jar_path_.empty())
        return "scrcpy-server.jar not found in tools/";
    std::vector<std::string> tries;
    {
        std::lock_guard lk(scrcpy_mutex_);
        if (!addr.empty()) tries.push_back(addr);
        else tries.assign(wifi_history_.rbegin(), wifi_history_.rend());
        // A phone that is still mirroring needs nothing; reconnecting it
        // would drop a working session.
        std::string live;
        for (auto& s : scrcpy_sessions_)
            if (s && std::find(tries.begin(), tries.end(), s->serial) != tries.end()) {
                live = s->serial;
                tries.erase(std::find(tries.begin(), tries.end(), s->serial));
            }
        if (tries.empty() && !live.empty()) return "Mirroring " + live + " (already)";
    }
    if (tries.empty())
        return "No Wi-Fi phone connected before. Give the ip:port shown on the phone under "
               "Developer options > Wireless debugging.";
    std::string last;
    for (auto& a : tries) {
        if (a.find(':') == std::string::npos) { last = "Use ip:port, e.g. 192.168.1.50:41235."; continue; }
        android_drop_sessions_for_ip_(a.substr(0, a.find(':')));
        std::string m;
        if (!adb_.connect(a, &m)) {
            last = "Connect failed at " + a + ": " + m +
                   " The port changes each time Wireless debugging restarts; read it again on the phone. "
                   "A phone that was never paired must be paired first in PhoneMimi (press A).";
            continue;
        }
        std::cout << "[App] Android connect (Wi-Fi): " << a << "\n";
        std::string err;
        if (start_android_session_(a, &err)) return "Mirroring " + a;
        last = "Connected " + a + " but " + err;
    }
    return last;
}

// Address the phone can be reached at from another network: a Tailscale
// address (100.64.0.0/10) first, then Wi-Fi. `ip_out` is `ip -4 -o addr show`.
static std::string pick_remote_ip(const std::string& ip_out) {
    std::string wifi;
    size_t pos = 0;
    while ((pos = ip_out.find(" inet ", pos)) != std::string::npos) {
        pos += 6;
        std::string ip = ip_out.substr(pos, ip_out.find_first_of("/ ", pos) - pos);
        size_t line = ip_out.rfind('\n', pos);
        std::string ifname = ip_out.substr(line == std::string::npos ? 0 : line + 1, 40);
        int a = 0, b = 0;
        if (std::sscanf(ip.c_str(), "%d.%d.", &a, &b) != 2) continue;
        if (a == 100 && b >= 64 && b <= 127) return ip;
        if (wifi.empty() && ifname.find("wlan") != std::string::npos) wifi = ip;
    }
    return wifi;
}

std::string App::android_enable_remote(const std::string& serial) {
    constexpr int kPort = 5555;
    std::string out;
    adb_.run_shell(serial, "ip -4 -o addr show", &out);
    std::string ip = pick_remote_ip(out);
    if (ip.empty())
        return "The phone has no Wi-Fi or Tailscale address. Turn on Tailscale on the phone and try again.";

    std::string m;
    if (adb_.run({"-s", serial, "tcpip", std::to_string(kPort)}, &m, 10000) != 0)
        return "Could not switch the phone to remote mode: " + m;
    // adbd restarted, so the current mirror is dead; clean it up.
    android_disconnect(serial);

    std::string addr = ip + ":" + std::to_string(kPort);
    bool ok = false;
    for (int i = 0; i < 10 && !ok; ++i) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        ok = adb_.connect(addr, &m);
    }
    if (!ok) return "Remote mode is on, but " + addr + " did not answer: " + m;
    std::cout << "[App] Android remote ready: " << addr << "\n";

    // Mirror again: over the cable if it is still plugged in, else the new address.
    std::string err;
    if (!is_usb_serial(serial) || !start_android_session_(serial, &err))
        start_android_session_(addr, &err);
    return "Remote ready " + addr;
}

std::string App::android_connect_usb() {
    if (android_jar_path_.empty())
        return "scrcpy-server.jar not found in tools/";

    auto is_usb = is_usb_serial;

    std::vector<android::DeviceInfo> usb;
    // The adb server may need a moment to notice a freshly plugged phone.
    for (int i = 0; i < 6; ++i) {
        usb.clear();
        for (auto& d : adb_.list_devices())
            if (is_usb(d.serial)) usb.push_back(d);
        if (!usb.empty()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if (usb.empty())
        return "No USB phone found. Plug in the cable, turn on USB debugging "
               "(Developer options) and set the USB mode to File transfer.";

    std::string last_problem;
    for (auto& d : usb) {
        if (d.state == "unauthorized") {
            last_problem = "The phone is waiting for approval: unlock it and tap "
                           "Allow on the 'Allow USB debugging?' prompt, then try again.";
            continue;
        }
        if (d.state != "device") {
            last_problem = "The phone is '" + d.state + "'. Re-plug the cable and try again.";
            continue;
        }
        bool running = false;
        {
            std::lock_guard lk(scrcpy_mutex_);
            for (auto& s : scrcpy_sessions_)
                if (s && s->serial == d.serial) { running = true; break; }
        }
        if (running) { last_problem = "That phone is already being mirrored."; continue; }

        std::string err;
        if (!start_android_session_(d.serial, &err)) return err;
        return "Mirroring " + d.serial;
    }
    return last_problem.empty() ? "No usable USB phone found." : last_problem;
}

// Stops every mirror and starts it again, keeping the adb connections (unlike
// android_disconnect, which would drop a Wi-Fi phone).
void App::android_restart_sessions() {
    static std::mutex one_at_a_time;
    std::lock_guard restarting(one_at_a_time);

    std::vector<std::unique_ptr<AndroidSession>> stopped;
    std::string active;
    {
        std::lock_guard lk(scrcpy_mutex_);
        active = active_android_serial_;
        stopped.swap(scrcpy_sessions_);
    }
    // The shown phone goes last: starting a session makes it the active one.
    std::stable_partition(stopped.begin(), stopped.end(),
        [&](const std::unique_ptr<AndroidSession>& s) { return s && s->serial != active; });
    for (auto& s : stopped) {
        if (!s) continue;
        if (s->receiver) s->receiver->stop();
#ifdef ENABLE_MCP
        frame_tap_.drop(s->serial);
#endif
        UsageLog::log_session_end("Android", s->serial + (s->model.empty() ? "" : (" " + s->model)));
        std::string err;
        if (!start_android_session_(s->serial, &err))
            std::cerr << "[Android] restart failed for " << s->serial << ": " << err << "\n";
    }
}

void App::android_disconnect(const std::string& serial) {
    std::vector<std::unique_ptr<AndroidSession>> stopped;
    {
        std::lock_guard lk(scrcpy_mutex_);
        scrcpy_sessions_.erase(
            std::remove_if(scrcpy_sessions_.begin(), scrcpy_sessions_.end(),
                [&](std::unique_ptr<AndroidSession>& s) {
                    if (!s) return true;
                    if (!serial.empty() && s->serial != serial) return false;
                    stopped.push_back(std::move(s));
                    return true;
                }),
            scrcpy_sessions_.end());
    }
    for (auto& s : stopped) {
        if (!s) continue;
        if (s->receiver) s->receiver->stop();
#ifdef ENABLE_MCP
        frame_tap_.drop(s->serial);
#endif
        adb_.disconnect(s->serial);
        std::string device_label = s->serial + (s->model.empty() ? "" : (" " + s->model));
        UsageLog::log_session_end("Android", device_label);
    }
    // If the (or one of the) torn-down sessions was the active source,
    // either fall back to the most-recent remaining session or return to
    // the waiting screen.
    bool should_reset = false;
    std::string fallback;
    {
        std::lock_guard lk(scrcpy_mutex_);
        bool active_gone = active_android_serial_.empty();
        for (auto& s : stopped)
            if (s && s->serial == active_android_serial_) { active_gone = true; break; }
        if (active_gone) {
            if (!scrcpy_sessions_.empty() && scrcpy_sessions_.back())
                fallback = scrcpy_sessions_.back()->serial;
            active_android_serial_ = fallback;
        }
        if (fallback.empty() && scrcpy_sessions_.empty()) {
            int expected = static_cast<int>(Source::Android);
            if (active_source_.compare_exchange_strong(
                    expected, static_cast<int>(Source::None)))
                should_reset = true;
        }
    }
    if (should_reset) {
        renderer_.request_reset();
    }
}

} // namespace opm

#endif // ENABLE_ANDROID
