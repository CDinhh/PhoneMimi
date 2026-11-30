#pragma once

#ifdef ENABLE_ANDROID

#include <opm/media/decoder.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace opm::android {

// Wireless Android screen-mirror receiver based on the scrcpy server
// (Apache-2.0, https://github.com/Genymobile/scrcpy).
//
// Setup on the phone (one time):
//   Settings -> Developer options -> Wireless debugging -> ON
//   Tap "Pair device with pairing code" — phone shows IP:PORT + 6-digit code
//
// Setup on the PC (one time per phone):
//   AdbController::pair(ip_port, code)        — registers RSA trust
//
// Every session:
//   AdbController::connect(ip:5555)           — opens ADB transport
//   ScrcpyReceiver::start({ device_serial })  — pushes JAR, runs server,
//                                                streams H.264 NALs into the
//                                                supplied media::Decoder.
//
// No app is ever installed on the phone. The 70 KB scrcpy-server.jar lives
// only in /data/local/tmp on the device and is wiped on reboot.

struct DeviceInfo {
    std::string serial;          // ADB serial, e.g. "192.168.1.42:5555"
    std::string state;           // "device", "offline", "unauthorized", ...
    std::string model;           // ro.product.model (filled on demand)
    std::string android_version; // ro.build.version.release
};

class AdbController {
public:
    AdbController();
    ~AdbController();

    // Path to adb.exe. Defaults to "adb" (must be on PATH); the installer is
    // expected to ship Android Platform-Tools next to PhoneMimi.exe.
    void set_adb_path(const std::string& path) { adb_path_ = path; }
    const std::string& adb_path() const { return adb_path_; }

    // Run `adb pair <ip:port>` and pipe the supplied 6-digit code in.
    // Returns true if the device reported successful pairing.
    bool pair(const std::string& ip_port, const std::string& code,
              std::string* out_message = nullptr);

    // `adb connect <ip:port>` — opens or reuses a TCP transport.
    bool connect(const std::string& ip_port, std::string* out_message = nullptr);

    // `adb disconnect [<ip:port>]`.
    bool disconnect(const std::string& ip_port = {});

    // `adb devices -l`, parsed.
    // 0 = no deadline. Unauthorized phones are dropped unless asked for.
    std::vector<DeviceInfo> list_devices(int timeout_ms = 0, bool keep_unauthorized = false);

    // `adb mdns services` — returns one entry per discovered service.
    // adb ships its own mDNS implementation that often works even when
    // the system Bonjour stack does not (e.g. on AP-isolated Wi-Fi).
    struct MdnsService {
        std::string name;     // e.g. "adb-XXX-YYY._adb-tls-connect._tcp."
        std::string type;     // "_adb-tls-connect._tcp." or "_adb-tls-pairing._tcp."
        std::string ip_port;  // "192.168.1.50:42745"
    };
    std::vector<MdnsService> mdns_services();

    // `adb mdns check` — returns the daemon's self-report.
    std::string mdns_check();

    // Forcefully terminate the adb server. The next command spawns a fresh
    // one, which re-runs mDNS browse — useful when the Bonjour browse has
    // gone stale after a network change or system sleep/wake.
    bool kill_server();

    // `adb -s <serial> shell <cmd>` — captures stdout/stderr.
    int run_shell(const std::string& serial, const std::string& cmd,
                  std::string* out_stdout = nullptr);

    // `adb -s <serial> push <local> <remote>`.
    bool push(const std::string& serial,
              const std::string& local, const std::string& remote);

    // `adb -s <serial> reverse <remote> <local>`.
    bool reverse(const std::string& serial,
                 const std::string& remote, const std::string& local);
    bool reverse_remove(const std::string& serial, const std::string& remote);

    // Any adb command; output is stdout+stderr. Returns the exit code, or
    // -2 when it ran longer than timeout_ms and was killed.
    int run(const std::vector<std::string>& args, std::string* out, int timeout_ms);
    // Makes every run() in flight return -2 now (app exit).
    void cancel_all() { cancel_ = true; }

private:
    std::string adb_path_ = "adb";
    std::atomic<bool> cancel_{false};

    // Synchronously run an adb command, optionally feeding stdin and
    // capturing stdout. Returns the process exit code (or -1 on spawn fail).
    int run_(const std::vector<std::string>& args,
             const std::string& stdin_data,
             std::string* out_stdout);
};

class ScrcpyReceiver {
public:
    ScrcpyReceiver();
    ~ScrcpyReceiver();

    struct Config {
        std::string device_serial;            // e.g. "192.168.1.42:5555"
        std::string server_jar_path;          // local path to scrcpy-server.jar
        std::string scrcpy_version = "3.0";   // must match the JAR version
        uint16_t local_port = 27183;          // host side of the reverse tunnel
        int max_size = 1920;                  // resize-to-fit-square pixels
        int bit_rate = 8'000'000;             // bits/s (H.264)
        int max_fps = 60;
        bool control = true;                  // open the control channel (mouse/keyboard)
        bool hide_soft_keyboard = true;       // keep the on-screen keyboard of the phone down
        bool screen_off = false;              // switch the phone display off once connected
        bool audio = false;                   // forward the phone's sound (Android 11+)
        bool audio_dup = true;                // keep playing on the phone too (Android 13+)
    };

    // Spawns the scrcpy server on the device, opens the reverse tunnel,
    // accepts the device's callback connection, and starts pumping H.264
    // NAL units into the supplied callback.
    bool start(const Config& cfg, AdbController& adb);
    void stop();

    bool is_running() const { return running_.load(); }

    void set_video_callback(media::OnVideoFrame cb) { on_video_ = std::move(cb); }
    void set_disconnect_callback(std::function<void()> cb) { on_disconnect_ = std::move(cb); }
    // 44.1 kHz stereo s16 frames of the phone's sound (when Config::audio).
    void set_audio_callback(media::OnAudioFrame cb) { on_audio_ = std::move(cb); }
    // Text the user copied on the phone (scrcpy clipboard sync).
    void set_clipboard_callback(std::function<void(const std::string&)> cb) { on_clipboard_ = std::move(cb); }

    // After start() succeeds, these are populated from the device metadata
    // header sent by the scrcpy server.
    const std::string& device_name() const { return device_name_; }
    int video_width() const  { return video_w_; }
    int video_height() const { return video_h_; }

    // ---- Input injection (scrcpy control channel). All calls are cheap,
    // thread-safe and silently ignored if the control channel is not up.
    // Coordinates are in video pixels; (fw, fh) is the video frame size the
    // coordinates refer to.
    bool control_ready() const { return ctrl_sock_ != (uintptr_t)-1; }
    // action: 0 = down, 1 = up, 2 = move.
    bool send_touch(int action, int x, int y, int fw, int fh);
    bool send_scroll(int x, int y, int fw, int fh, float hscroll, float vscroll);
    // action: 0 = down, 1 = up. keycode = Android KEYCODE_*.
    bool send_key(int action, int keycode, int meta = 0);
    bool send_text(const std::string& utf8);
    // Typing from the PC keyboard: key presses, like an external keyboard.
    bool type_keys(const std::string& ascii);
    // Sets the phone clipboard and (if paste) pastes it.
    bool send_clipboard(const std::string& utf8, bool paste);
    // Types into a terminal app, which ignores the paste key.
    bool send_to_terminal(const std::string& utf8);
    // Turns the phone's own display off (mirroring continues) or back on.
    bool send_display_power(bool on);

private:
    bool send_ctrl_(const uint8_t* data, size_t n);
    void attach_virtual_keyboard_();
    std::chrono::steady_clock::time_point next_paste_{};
    void worker_();
    void audio_worker_();

    Config cfg_;
    AdbController* adb_ = nullptr;

    std::atomic<bool> running_{false};
    std::thread thread_;

    std::string device_name_;
    int video_w_ = 0;
    int video_h_ = 0;

    std::unique_ptr<media::Decoder> decoder_;

    media::OnVideoFrame on_video_;
    std::function<void()> on_disconnect_;
    media::OnAudioFrame on_audio_;
    std::function<void(const std::string&)> on_clipboard_;
    uintptr_t audio_sock_ = (uintptr_t)-1;
    std::thread audio_thread_;

    // Opaque handles — kept as void*/uintptr_t so this header avoids
    // dragging in <winsock2.h> / <windows.h> for every translation unit.
    uintptr_t sock_ = (uintptr_t)-1;   // SOCKET / int
    void*     server_proc_ = nullptr;  // HANDLE on Windows
    uintptr_t ctrl_sock_ = (uintptr_t)-1;  // control channel (or -1)
    std::mutex ctrl_mutex_;
    std::thread ctrl_drain_;                // reads device->PC messages (clipboard)
    uint64_t clip_seq_ = 1;
};

} // namespace opm::android

#endif // ENABLE_ANDROID
