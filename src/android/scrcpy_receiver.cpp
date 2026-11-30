// Wireless Android screen mirror via the scrcpy server protocol.
//
// scrcpy server stream layout (v2.x / v3.x, video-only mode):
//   uint8[64]  device_name (NUL-padded)
//   uint32 BE  codec_id           ('h264' / 'h265' / 'av01')
//   uint32 BE  width
//   uint32 BE  height
//   --- repeating frames ---
//   uint64 BE  pts_us  (top bit  = SCRCPY_PACKET_FLAG_CONFIG,
//                       next bit = SCRCPY_PACKET_FLAG_KEY_FRAME on 2.x+)
//   uint32 BE  payload_size
//   uint8[size] H.264 / H.265 bitstream (Annex-B; SPS/PPS arrive as a
//               config-flagged packet ahead of the first key frame).

#ifdef ENABLE_ANDROID

#include <opm/android/scrcpy_receiver.h>
#include <opm/android/scrcpy_util.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <mutex>
#include <sstream>

extern "C" {
#include <libavcodec/avcodec.h>
}

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #define NOMINMAX
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>
  #pragma comment(lib, "ws2_32.lib")
  using socket_t = SOCKET;
  static constexpr socket_t INVALID_SOCK = INVALID_SOCKET;
  #define CLOSESOCK closesocket
#else
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <unistd.h>
  using socket_t = int;
  static constexpr socket_t INVALID_SOCK = -1;
  #define CLOSESOCK ::close
#endif

namespace opm::android {

// ----------------------------------------------------------------------------
// Process helpers (Windows). Non-Windows paths are stubs for now.
// ----------------------------------------------------------------------------

#ifdef _WIN32
namespace {

std::string quote_arg(const std::string& a) {
    if (!a.empty() && a.find_first_of(" \t\"") == std::string::npos) return a;
    std::string out = "\"";
    for (char c : a) {
        if (c == '"') out += '\\';
        out += c;
    }
    out += '"';
    return out;
}

// timeout_ms > 0: kill the child and return -2 once it has run that long,
// even if it never closes its output (e.g. `adb shell top`).
int spawn_capture(const std::string& exe,
                  const std::vector<std::string>& args,
                  const std::string& stdin_data,
                  std::string* out_stdout,
                  int timeout_ms = 0,
                  const std::atomic<bool>* cancel = nullptr) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE in_r=nullptr, in_w=nullptr, out_r=nullptr, out_w=nullptr;
    if (!CreatePipe(&in_r, &in_w, &sa, 0)) return -1;
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    if (!CreatePipe(&out_r, &out_w, &sa, 0)) {
        CloseHandle(in_r); CloseHandle(in_w);
        return -1;
    }
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);

    std::string cmdline = quote_arg(exe);
    for (auto& a : args) { cmdline += ' '; cmdline += quote_arg(a); }

    // Inherit ONLY the two pipe ends. With a plain bInheritHandles=TRUE the
    // adb daemon forked by the first adb call also inherits our listening
    // sockets (AirPlay 7000/7100) and keeps them open after we exit, so the
    // next launch can't receive iPhone connections.
    HANDLE inherit[2] = { in_r, out_w };
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<char> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) ||
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   inherit, sizeof(inherit), nullptr, nullptr)) {
        CloseHandle(in_r); CloseHandle(in_w); CloseHandle(out_r); CloseHandle(out_w);
        return -1;
    }

    // UTF-16 so non-ASCII paths and text (e.g. Vietnamese) reach adb intact.
    std::wstring wcmd;
    if (int wn = MultiByteToWideChar(CP_UTF8, 0, cmdline.c_str(), (int)cmdline.size(), nullptr, 0); wn > 0) {
        wcmd.resize((size_t)wn);
        MultiByteToWideChar(CP_UTF8, 0, cmdline.c_str(), (int)cmdline.size(), wcmd.data(), wn);
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.StartupInfo.wShowWindow = SW_HIDE;
    si.StartupInfo.hStdInput  = in_r;
    si.StartupInfo.hStdOutput = out_w;
    si.StartupInfo.hStdError  = out_w;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};

    BOOL ok = CreateProcessW(nullptr, wcmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                             nullptr, nullptr, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    CloseHandle(in_r);
    CloseHandle(out_w);
    if (!ok) {
        CloseHandle(in_w); CloseHandle(out_r);
        return -1;
    }

    if (!stdin_data.empty()) {
        DWORD written = 0;
        WriteFile(in_w, stdin_data.data(), (DWORD)stdin_data.size(), &written, nullptr);
    }
    CloseHandle(in_w);

    if (out_stdout) out_stdout->clear();
    char buf[4096];
    DWORD n = 0;
    if (timeout_ms > 0) {
        // Keep at most 8 MB (UI dumps are a few hundred KB) but keep
        // draining so the child never blocks on a full pipe.
        const size_t kCap = 8u << 20;
        const ULONGLONG deadline = GetTickCount64() + (ULONGLONG)timeout_ms;
        for (;;) {
            DWORD avail = 0;
            if (!PeekNamedPipe(out_r, nullptr, 0, nullptr, &avail, nullptr)) break;  // EOF
            if (GetTickCount64() >= deadline || (cancel && cancel->load())) {
                TerminateProcess(pi.hProcess, 1);
                WaitForSingleObject(pi.hProcess, 1000);
                CloseHandle(out_r);
                CloseHandle(pi.hProcess);
                CloseHandle(pi.hThread);
                return -2;
            }
            if (avail > 0) {
                if (!ReadFile(out_r, buf, sizeof(buf), &n, nullptr) || n == 0) break;
                if (out_stdout && out_stdout->size() < kCap) out_stdout->append(buf, n);
                continue;
            }
            Sleep(10);
        }
    } else {
        while (ReadFile(out_r, buf, sizeof(buf), &n, nullptr) && n > 0) {
            if (out_stdout) out_stdout->append(buf, n);
        }
    }
    CloseHandle(out_r);

    // Bound the wait so a hung adb (known to happen after a phone
    // disconnects, sleep/wake, or network change) can never freeze the
    // caller. 10 s is generous for any normal adb command. If we time
    // out we kill the child so its handles drop and we don't leak it.
    DWORD wait_rc = WaitForSingleObject(pi.hProcess, 10000);
    if (wait_rc == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 1000);
    }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)code;
}

HANDLE spawn_detached(const std::string& exe,
                      const std::vector<std::string>& args) {
    std::string cmdline = quote_arg(exe);
    for (auto& a : args) { cmdline += ' '; cmdline += quote_arg(a); }

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessA(nullptr, cmdline.data(), nullptr, nullptr, FALSE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (!ok) return nullptr;
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

} // namespace
#else
namespace {
int spawn_capture(const std::string&, const std::vector<std::string>&,
                  const std::string&, std::string*, int = 0,
                  const std::atomic<bool>* = nullptr) { return -1; }
void* spawn_detached(const std::string&, const std::vector<std::string>&) { return nullptr; }
}
#endif

// ----------------------------------------------------------------------------
// AdbController
// ----------------------------------------------------------------------------

AdbController::AdbController() {
    // Force adb to use its built-in (openscreen) mDNS backend instead of
    // Bonjour. The Bonjour backend frequently goes stale after sleep/wake
    // or a network change and silently reports 0 entries even when the
    // phone is perfectly reachable. Openscreen is more reliable on
    // Windows. Set before the adb server is started so it inherits the
    // env var; if a server is already running with the wrong backend, the
    // pair workflow will kill_server() once to recycle it.
#ifdef _WIN32
    SetEnvironmentVariableA("ADB_MDNS_OPENSCREEN", "1");
#endif
}
AdbController::~AdbController() = default;

int AdbController::run(const std::vector<std::string>& args,
                       std::string* out, int timeout_ms) {
    return spawn_capture(adb_path_, args, {}, out, timeout_ms, &cancel_);
}

int AdbController::run_(const std::vector<std::string>& args,
                        const std::string& stdin_data,
                        std::string* out_stdout) {
    return spawn_capture(adb_path_, args, stdin_data, out_stdout);
}

bool AdbController::pair(const std::string& ip_port,
                         const std::string& code,
                         std::string* out_message) {
    std::string out;
    int rc = run_({"pair", ip_port}, code + "\n", &out);
    if (out_message) *out_message = out;
    return rc == 0 && out.find("Successfully paired") != std::string::npos;
}

bool AdbController::connect(const std::string& ip_port, std::string* out_message) {
    std::string out;
    int rc = run_({"connect", ip_port}, {}, &out);
    if (out_message) *out_message = out;
    return rc == 0 &&
           (out.find("connected") != std::string::npos ||
            out.find("already")   != std::string::npos);
}

bool AdbController::disconnect(const std::string& ip_port) {
    std::vector<std::string> args = {"disconnect"};
    if (!ip_port.empty()) args.push_back(ip_port);
    return run_(args, {}, nullptr) == 0;
}

std::vector<AdbController::MdnsService> AdbController::mdns_services() {
    std::vector<MdnsService> result;
    std::string out;
    if (run_({"mdns", "services"}, {}, &out) != 0) return result;

    // Output:
    //   List of discovered mdns services
    //   adb-XXXX-YYYY\t_adb-tls-connect._tcp.\t192.168.1.50:42745
    // Some adb builds use spaces instead of tabs.
    std::istringstream iss(out);
    std::string line;
    std::getline(iss, line); // header
    while (std::getline(iss, line)) {
        if (line.empty()) continue;
        std::istringstream ls(line);
        MdnsService s;
        ls >> s.name >> s.type >> s.ip_port;
        if (s.ip_port.empty() || s.ip_port.find(':') == std::string::npos) continue;
        result.push_back(std::move(s));
    }
    return result;
}

std::string AdbController::mdns_check() {
    std::string out;
    run_({"mdns", "check"}, {}, &out);
    return out;
}

bool AdbController::kill_server() {
    return run_({"kill-server"}, {}, nullptr) == 0;
}

std::vector<DeviceInfo> AdbController::list_devices(int timeout_ms, bool keep_unauthorized) {
    std::vector<DeviceInfo> result;
    std::string out;
    int rc = timeout_ms > 0 ? spawn_capture(adb_path_, {"devices", "-l"}, {}, &out, timeout_ms, &cancel_)
                            : run_({"devices", "-l"}, {}, &out);
    if (rc != 0) return result;

    std::istringstream iss(out);
    std::string line;
    std::getline(iss, line); // header "List of devices attached"
    while (std::getline(iss, line)) {
        if (line.empty()) continue;
        std::istringstream ls(line);
        DeviceInfo d;
        ls >> d.serial >> d.state;
        if (d.serial.empty()) continue;
        if (d.state == "offline" ||
            (!keep_unauthorized && d.state.find("unauthorized") != std::string::npos)) continue;
        auto mp = line.find("model:");
        if (mp != std::string::npos) {
            auto ep = line.find(' ', mp);
            d.model = line.substr(mp + 6,
                ep == std::string::npos ? std::string::npos : ep - (mp + 6));
        }
        result.push_back(std::move(d));
    }
    return result;
}

int AdbController::run_shell(const std::string& serial,
                              const std::string& cmd,
                              std::string* out_stdout) {
    return run_({"-s", serial, "shell", cmd}, {}, out_stdout);
}

bool AdbController::push(const std::string& serial,
                          const std::string& local,
                          const std::string& remote) {
    return run_({"-s", serial, "push", local, remote}, {}, nullptr) == 0;
}

bool AdbController::reverse(const std::string& serial,
                             const std::string& remote,
                             const std::string& local) {
    return run_({"-s", serial, "reverse", remote, local}, {}, nullptr) == 0;
}

bool AdbController::reverse_remove(const std::string& serial,
                                    const std::string& remote) {
    return run_({"-s", serial, "reverse", "--remove", remote}, {}, nullptr) == 0;
}

// ----------------------------------------------------------------------------
// ScrcpyReceiver
// ----------------------------------------------------------------------------

namespace {

bool read_exact(socket_t s, void* buf, size_t n) {
    auto* p = (char*)buf;
    while (n > 0) {
        int got = ::recv(s, p, (int)n, 0);
        if (got <= 0) return false;
        p += got; n -= (size_t)got;
    }
    return true;
}

uint32_t be32(const uint8_t* b) {
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 |
           (uint32_t)b[2] << 8  | (uint32_t)b[3];
}
uint64_t be64(const uint8_t* b) {
    return ((uint64_t)be32(b) << 32) | (uint64_t)be32(b + 4);
}

constexpr uint64_t SCRCPY_PTS_FLAG_CONFIG = 1ULL << 63;
constexpr uint64_t SCRCPY_PTS_MASK         = (1ULL << 62) - 1;

constexpr uint32_t fourcc(const char (&s)[5]) {
    return (uint32_t)(uint8_t)s[0] << 24 | (uint32_t)(uint8_t)s[1] << 16 |
           (uint32_t)(uint8_t)s[2] << 8  | (uint32_t)(uint8_t)s[3];
}

} // namespace

ScrcpyReceiver::ScrcpyReceiver() = default;

ScrcpyReceiver::~ScrcpyReceiver() {
    stop();
}

bool ScrcpyReceiver::start(const Config& cfg, AdbController& adb) {
    if (running_.load()) return true;
    cfg_ = cfg;
    adb_ = &adb;

    if (cfg.device_serial.empty() || cfg.server_jar_path.empty()) {
        std::cerr << "[scrcpy] missing device_serial or server_jar_path\n";
        return false;
    }

#ifdef _WIN32
    static std::once_flag wsa_once;
    std::call_once(wsa_once, [] {
        WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    });
#endif

    // 1. Push the scrcpy server jar.
    std::cout << "[scrcpy] pushing " << cfg.server_jar_path << " ...\n";
    if (!adb.push(cfg.device_serial, cfg.server_jar_path,
                  "/data/local/tmp/scrcpy-server.jar")) {
        std::cerr << "[scrcpy] adb push failed\n";
        return false;
    }

    // 2. Open localhost listener BEFORE spawning the device-side server.
    socket_t listen_sock = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_sock == INVALID_SOCK) return false;
    int yes = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR,
               (const char*)&yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(cfg.local_port);
    if (::bind(listen_sock, (sockaddr*)&addr, sizeof(addr)) != 0 ||
        ::listen(listen_sock, 2) != 0) {
        std::cerr << "[scrcpy] could not bind 127.0.0.1:" << cfg.local_port << "\n";
        CLOSESOCK(listen_sock);
        return false;
    }

    // 3. Reverse-tunnel device's localabstract:scrcpy → our local_port.
    adb.reverse_remove(cfg.device_serial, "localabstract:scrcpy");
    if (!adb.reverse(cfg.device_serial, "localabstract:scrcpy",
                     "tcp:" + std::to_string(cfg.local_port))) {
        std::cerr << "[scrcpy] adb reverse failed\n";
        CLOSESOCK(listen_sock);
        return false;
    }

    // 4. Spawn the scrcpy server. tunnel_forward=false → server connects
    //    out to the localabstract socket (which our reverse tunnel exposes).
    std::vector<std::string> srv_args = {
        "-s", cfg.device_serial,
        "shell",
        std::string("CLASSPATH=/data/local/tmp/scrcpy-server.jar ") +
        "app_process / com.genymobile.scrcpy.Server " + cfg.scrcpy_version +
        " video_codec=h264" +
        (cfg.audio ? std::string(" audio=true audio_codec=raw") + (cfg.audio_dup ? " audio_dup=true" : "")
                   : std::string(" audio=false")) +
        (cfg.control ? " control=true" : " control=false") +
        " max_size=" + std::to_string(cfg.max_size) +
        " video_bit_rate=" + std::to_string(cfg.bit_rate) +
        " max_fps=" + std::to_string(cfg.max_fps) +
        " tunnel_forward=false" +
        " send_device_meta=true" +
        " send_codec_meta=true" +
        " send_frame_meta=true" +
        " cleanup=true"
    };
    std::cout << "[scrcpy] starting server v" << cfg.scrcpy_version
              << " on " << cfg.device_serial << "\n";

#ifdef _WIN32
    server_proc_ = spawn_detached(adb.adb_path(), srv_args);
    if (!server_proc_) {
        std::cerr << "[scrcpy] failed to spawn adb shell for server\n";
        CLOSESOCK(listen_sock);
        adb.reverse_remove(cfg.device_serial, "localabstract:scrcpy");
        return false;
    }
#endif

    // 5. Wait up to 10 s for the device callback.
    fd_set rfds; FD_ZERO(&rfds); FD_SET(listen_sock, &rfds);
    timeval tv{10, 0};
    int r = select((int)listen_sock + 1, &rfds, nullptr, nullptr, &tv);
    if (r <= 0) {
        std::cerr << "[scrcpy] device did not connect within 10 s — "
                     "is wireless debugging on and the device unlocked?\n";
        CLOSESOCK(listen_sock);
        adb.reverse_remove(cfg.device_serial, "localabstract:scrcpy");
        return false;
    }
    socket_t s = ::accept(listen_sock, nullptr, nullptr);
    // The server connects video, then audio (if on), then control.
    socket_t as = INVALID_SOCK;
    if (s != INVALID_SOCK && cfg.audio) {
        fd_set ra; FD_ZERO(&ra); FD_SET(listen_sock, &ra);
        timeval tva{5, 0};
        if (select((int)listen_sock + 1, &ra, nullptr, nullptr, &tva) > 0)
            as = ::accept(listen_sock, nullptr, nullptr);
        if (as == INVALID_SOCK)
            std::cerr << "[scrcpy] audio channel did not connect; no sound\n";
    }
    socket_t cs = INVALID_SOCK;
    if (s != INVALID_SOCK && cfg.control) {
        fd_set r2; FD_ZERO(&r2); FD_SET(listen_sock, &r2);
        timeval tv2{5, 0};
        if (select((int)listen_sock + 1, &r2, nullptr, nullptr, &tv2) > 0)
            cs = ::accept(listen_sock, nullptr, nullptr);
        if (cs == INVALID_SOCK)
            std::cerr << "[scrcpy] control channel did not connect; view-only\n";
    }
    CLOSESOCK(listen_sock);
    if (s == INVALID_SOCK) {
        std::cerr << "[scrcpy] accept() failed\n";
        adb.reverse_remove(cfg.device_serial, "localabstract:scrcpy");
        return false;
    }
    sock_ = (uintptr_t)s;
    if (cs != INVALID_SOCK) {
        int nodelay = 1;
        setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay));
        ctrl_sock_ = (uintptr_t)cs;
        // Device messages: clipboard text goes to on_clipboard_, acks and
        // UHID output are skipped. Always read so the server never blocks.
        ctrl_drain_ = std::thread([this, cs] {
            std::vector<uint8_t> pending;
            uint8_t buf[4096];
            bool parse = true;
            while (true) {
                int n = ::recv(cs, (char*)buf, (int)sizeof(buf), 0);
                if (n <= 0) break;
                if (!parse) continue;
                pending.insert(pending.end(), buf, buf + n);
                std::vector<std::string> clips;
                size_t used = parse_device_messages(pending.data(), pending.size(), &clips);
                if (used == SIZE_MAX) { parse = false; pending.clear(); continue; }
                pending.erase(pending.begin(), pending.begin() + (std::ptrdiff_t)used);
                if (on_clipboard_)
                    for (auto& c : clips) on_clipboard_(c);
            }
        });
    }
    if (cfg.hide_soft_keyboard && control_ready()) attach_virtual_keyboard_();
    if (cfg.screen_off) send_display_power(false);
    std::cout << "[scrcpy] device connected" << (cs != INVALID_SOCK ? " (control on)" : "") << "\n";

    running_.store(true);
    thread_ = std::thread([this] { worker_(); });
    if (as != INVALID_SOCK) {
        audio_sock_ = (uintptr_t)as;
        audio_thread_ = std::thread([this] { audio_worker_(); });
    }
    return true;
}

// Raw audio stream: u32 codec id, then packets of [u64 pts+flags][u32 size]
// [s16le stereo 48 kHz PCM]. Resampled to the 44.1 kHz output device.
void ScrcpyReceiver::audio_worker_() {
    socket_t s = (socket_t)audio_sock_;
    uint8_t hdr[12];
    if (!read_exact(s, hdr, 4)) return;
    uint32_t codec = be32(hdr);
    if (codec == 0 || codec == 1) {   // 0: disabled by the device, 1: capture error
        std::cerr << "[scrcpy] phone sound not available (Android 11+ needed)\n";
        return;
    }
    std::cout << "[scrcpy] phone sound on\n";
    PcmResampler48to441 rs;
    std::vector<uint8_t> pcm;
    std::vector<int16_t> out;
    while (running_.load()) {
        if (!read_exact(s, hdr, 12)) break;
        uint64_t pts_flags = be64(hdr);
        uint32_t size = be32(hdr + 8);
        if (size > (1u << 20)) break;
        pcm.resize(size);
        if (size && !read_exact(s, pcm.data(), size)) break;
        if (pts_flags >> 63) continue;   // config packet: nothing for raw PCM
        size_t frames = size / 4;
        std::vector<int16_t> in(frames * 2);
        std::memcpy(in.data(), pcm.data(), frames * 4);
        out.clear();
        rs.feed(in.data(), frames, &out);
        if (out.empty() || !on_audio_) continue;
        media::AudioFrame f;
        f.sample_rate = 44100;
        f.channels = 2;
        f.size = (int)(out.size() * 2);
        f.data = std::make_unique<uint8_t[]>((size_t)f.size);
        std::memcpy(f.data.get(), out.data(), (size_t)f.size);
        f.pts = (int64_t)(pts_flags & ((1ull << 62) - 1));
        on_audio_(std::move(f));
    }
}

void ScrcpyReceiver::stop() {
    bool was_running = running_.exchange(false);

    if (sock_ != (uintptr_t)INVALID_SOCK) {
        socket_t s = (socket_t)sock_;
#ifdef _WIN32
        shutdown(s, SD_BOTH);
#else
        shutdown(s, SHUT_RDWR);
#endif
    }
    if (was_running && thread_.joinable()) thread_.join();
    if (audio_sock_ != (uintptr_t)INVALID_SOCK) {
#ifdef _WIN32
        shutdown((socket_t)audio_sock_, SD_BOTH);
#else
        shutdown((socket_t)audio_sock_, SHUT_RDWR);
#endif
    }
    if (audio_thread_.joinable()) audio_thread_.join();
    if (audio_sock_ != (uintptr_t)INVALID_SOCK) {
        CLOSESOCK((socket_t)audio_sock_);
        audio_sock_ = (uintptr_t)INVALID_SOCK;
    }

    {
        std::lock_guard lk(ctrl_mutex_);
        if (ctrl_sock_ != (uintptr_t)INVALID_SOCK) {
#ifdef _WIN32
            shutdown((socket_t)ctrl_sock_, SD_BOTH);
#else
            shutdown((socket_t)ctrl_sock_, SHUT_RDWR);
#endif
        }
    }
    if (ctrl_drain_.joinable()) ctrl_drain_.join();
    {
        std::lock_guard lk(ctrl_mutex_);
        if (ctrl_sock_ != (uintptr_t)INVALID_SOCK) {
            CLOSESOCK((socket_t)ctrl_sock_);
            ctrl_sock_ = (uintptr_t)INVALID_SOCK;
        }
    }

    if (sock_ != (uintptr_t)INVALID_SOCK) {
        CLOSESOCK((socket_t)sock_);
        sock_ = (uintptr_t)INVALID_SOCK;
    }

#ifdef _WIN32
    if (server_proc_) {
        WaitForSingleObject((HANDLE)server_proc_, 1000);
        TerminateProcess((HANDLE)server_proc_, 0);
        CloseHandle((HANDLE)server_proc_);
        server_proc_ = nullptr;
    }
#endif

    if (adb_) adb_->reverse_remove(cfg_.device_serial, "localabstract:scrcpy");
    decoder_.reset();
}

void ScrcpyReceiver::worker_() {
    socket_t sock = (socket_t)sock_;

    // --- 1. device name (64 bytes, NUL-padded) ---
    uint8_t name_buf[64]{};
    if (!read_exact(sock, name_buf, sizeof(name_buf))) {
        std::cerr << "[scrcpy] header (device name) truncated\n";
        if (on_disconnect_) on_disconnect_();
        return;
    }
    device_name_.assign((const char*)name_buf,
                        strnlen((const char*)name_buf, sizeof(name_buf)));
    std::cout << "[scrcpy] device: " << device_name_ << "\n";

    // --- 2. codec metadata (12 bytes) ---
    uint8_t codec_meta[12];
    if (!read_exact(sock, codec_meta, sizeof(codec_meta))) {
        std::cerr << "[scrcpy] codec metadata truncated\n";
        if (on_disconnect_) on_disconnect_();
        return;
    }
    uint32_t codec_id = be32(codec_meta);
    video_w_ = (int)be32(codec_meta + 4);
    video_h_ = (int)be32(codec_meta + 8);
    std::cout << "[scrcpy] codec=0x" << std::hex << codec_id << std::dec
              << " " << video_w_ << "x" << video_h_ << "\n";

    int av_codec = AV_CODEC_ID_H264;
    if      (codec_id == fourcc("h264")) av_codec = AV_CODEC_ID_H264;
    else if (codec_id == fourcc("h265")) av_codec = AV_CODEC_ID_HEVC;
    else if (codec_id == fourcc("av01")) av_codec = AV_CODEC_ID_AV1;
    else std::cerr << "[scrcpy] unknown codec id; assuming h264\n";

    decoder_ = std::make_unique<media::Decoder>();
    if (!decoder_->init_video(av_codec)) {
        std::cerr << "[scrcpy] failed to init decoder\n";
        if (on_disconnect_) on_disconnect_();
        return;
    }
    decoder_->set_video_callback([this](media::VideoFrame f) {
        if (on_video_) on_video_(std::move(f));
    });

    // --- 3. frame loop ---
    std::vector<uint8_t> payload;
    payload.reserve(256 * 1024);

    while (running_.load()) {
        uint8_t hdr[12];
        if (!read_exact(sock, hdr, sizeof(hdr))) break;

        uint64_t pts_raw = be64(hdr);
        uint32_t size    = be32(hdr + 8);
        bool is_config   = (pts_raw & SCRCPY_PTS_FLAG_CONFIG) != 0;
        int64_t pts_us   = (int64_t)(pts_raw & SCRCPY_PTS_MASK);

        if (size == 0 || size > 16 * 1024 * 1024) {
            std::cerr << "[scrcpy] absurd frame size " << size << ", aborting\n";
            break;
        }

        payload.resize(size);
        if (!read_exact(sock, payload.data(), size)) break;

        decoder_->decode_video(payload.data(), payload.size(),
                               is_config ? 0 : pts_us);
    }

    std::cout << "[scrcpy] stream ended\n";
    if (on_disconnect_) on_disconnect_();
}


// ---------------------------------------------------------------------------
// Control channel (scrcpy v3.0 control_msg.c wire format, big-endian)
// ---------------------------------------------------------------------------
namespace {
inline void put16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
inline void put32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
inline void put64(uint8_t* p, uint64_t v) { put32(p, (uint32_t)(v >> 32)); put32(p + 4, (uint32_t)v); }
// Longest prefix of `s` that is <= max bytes and does not cut a UTF-8 char.
size_t utf8_prefix(const std::string& s, size_t max) {
    if (s.size() <= max) return s.size();
    size_t n = max;
    while (n > 0 && (static_cast<uint8_t>(s[n]) & 0xC0) == 0x80) --n;
    return n;
}
enum : uint8_t {
    MSG_KEYCODE = 0, MSG_TEXT = 1, MSG_TOUCH = 2, MSG_SCROLL = 3,
    MSG_SET_CLIPBOARD = 9, MSG_SET_DISPLAY_POWER = 10, MSG_UHID_CREATE = 12,
};
// Boot-protocol keyboard, same descriptor scrcpy registers for --keyboard=uhid.
const uint8_t HID_KEYBOARD_DESC[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x01,
    0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x75, 0x01, 0x95, 0x05, 0x91, 0x02,
    0x75, 0x03, 0x95, 0x01, 0x91, 0x01,
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x15, 0x00, 0x25, 0x65, 0x75, 0x08, 0x95, 0x06, 0x81, 0x00,
    0xC0,
};
// Time the phone gets to paste before its clipboard is overwritten; at ~20 ms
// apart the newer text was pasted twice.
constexpr std::chrono::milliseconds kPasteGap{100};
} // namespace

bool ScrcpyReceiver::send_ctrl_(const uint8_t* data, size_t n) {
    std::lock_guard lk(ctrl_mutex_);
    if (ctrl_sock_ == (uintptr_t)INVALID_SOCK) return false;
    socket_t s = (socket_t)ctrl_sock_;
    size_t off = 0;
    while (off < n) {
        int w = ::send(s, (const char*)data + off, (int)(n - off), 0);
        if (w <= 0) return false;
        off += (size_t)w;
    }
    return true;
}

bool ScrcpyReceiver::send_touch(int action, int x, int y, int fw, int fh) {
    if (!control_ready() || fw <= 0 || fh <= 0) return false;
    uint8_t b[32] = {};
    b[0] = MSG_TOUCH;
    b[1] = (uint8_t)action;                       // 0 down, 1 up, 2 move
    put64(b + 2, UINT64_MAX);                     // SC_POINTER_ID_MOUSE
    put32(b + 10, (uint32_t)x);
    put32(b + 14, (uint32_t)y);
    put16(b + 18, (uint32_t)fw);
    put16(b + 20, (uint32_t)fh);
    put16(b + 22, action == 1 ? 0 : 0xffff);      // pressure
    put32(b + 24, 1);                             // action button: primary
    put32(b + 28, action == 1 ? 0 : 1);           // buttons held
    return send_ctrl_(b, sizeof(b));
}

bool ScrcpyReceiver::send_scroll(int x, int y, int fw, int fh, float hs, float vs) {
    if (!control_ready() || fw <= 0 || fh <= 0) return false;
    auto fp = [](float f) {
        if (f > 1.0f) f = 1.0f;
        if (f < -1.0f) f = -1.0f;
        int32_t i = (int32_t)(f * 32768.0f);
        if (i >= 0x7fff) i = 0x7fff;
        if (i < -0x8000) i = -0x8000;
        return (uint16_t)(int16_t)i;
    };
    uint8_t b[21] = {};
    b[0] = MSG_SCROLL;
    put32(b + 1, (uint32_t)x);
    put32(b + 5, (uint32_t)y);
    put16(b + 9, (uint32_t)fw);
    put16(b + 11, (uint32_t)fh);
    put16(b + 13, fp(hs));
    put16(b + 15, fp(vs));
    put32(b + 17, 0);
    return send_ctrl_(b, sizeof(b));
}

bool ScrcpyReceiver::send_key(int action, int keycode, int meta) {
    if (!control_ready()) return false;
    uint8_t b[14] = {};
    b[0] = MSG_KEYCODE;
    b[1] = (uint8_t)action;
    put32(b + 2, (uint32_t)keycode);
    put32(b + 6, 0);
    put32(b + 10, (uint32_t)meta);
    return send_ctrl_(b, sizeof(b));
}

bool ScrcpyReceiver::send_text(const std::string& s) {
    if (!control_ready() || s.empty()) return false;
    size_t n = utf8_prefix(s, 300);
    std::vector<uint8_t> b(5 + n);
    b[0] = MSG_TEXT;
    put32(b.data() + 1, (uint32_t)n);
    memcpy(b.data() + 5, s.data(), n);
    return send_ctrl_(b.data(), b.size());
}

// Letters sent as "text" confuse the phone keyboard in terminal apps (Laban
// Key turned "comw" into "o-horn cm" in Termux); real keycodes do not.
bool ScrcpyReceiver::type_keys(const std::string& s) {
    for (char c : s) {
        int code = 0, meta = 0;
        bool sent = key_for_char(c, &code, &meta)
            ? send_key(0, code, meta) && send_key(1, code, meta)
            : send_text(std::string(1, c));
        if (!sent) return false;
    }
    return !s.empty();
}

bool ScrcpyReceiver::send_clipboard(const std::string& s, bool paste) {
    if (!control_ready() || s.empty()) return false;
    if (paste) {
        // The phone pastes asynchronously: changing the clipboard again
        // before it has done so would paste the newer text twice.
        using namespace std::chrono;
        auto now = steady_clock::now();
        if (now < next_paste_) std::this_thread::sleep_for(next_paste_ - now);
        next_paste_ = steady_clock::now() + kPasteGap;
    }
    size_t n = utf8_prefix(s, 256 * 1024);
    std::vector<uint8_t> b(14 + n);
    b[0] = MSG_SET_CLIPBOARD;
    put64(b.data() + 1, clip_seq_++);
    b[9] = paste ? 1 : 0;
    put32(b.data() + 10, (uint32_t)n);
    memcpy(b.data() + 14, s.data(), n);
    return send_ctrl_(b.data(), b.size());
}

bool ScrcpyReceiver::send_to_terminal(const std::string& s) {
    // Plain typed text goes as key events. Accents, newlines (they would run
    // commands one by one) and long text use Termux's own paste, Ctrl+Alt+V.
    bool plain = s.size() <= 300;
    for (unsigned char c : s) if (c < 0x20 || c > 0x7e) { plain = false; break; }
    if (plain) return type_keys(s);

    using namespace std::chrono;
    std::this_thread::sleep_until(next_paste_);   // same pacing as pasting
    next_paste_ = steady_clock::now() + kPasteGap;
    constexpr int kCtrlAlt = 0x1000 | 0x2000 | 0x02 | 0x10;   // META_CTRL(_LEFT), META_ALT(_LEFT)
    constexpr int kKeyV = 50;
    return send_clipboard(s, /*paste=*/false) &&
           send_key(0, kKeyV, kCtrlAlt) && send_key(1, kKeyV, kCtrlAlt);
}

// Registers a physical keyboard on the phone. We never type through it
// (text is injected); its presence alone makes Android keep the on-screen
// keyboard hidden when a text field is tapped.
void ScrcpyReceiver::attach_virtual_keyboard_() {
    uint8_t b[6 + sizeof(HID_KEYBOARD_DESC)];
    b[0] = MSG_UHID_CREATE;
    put16(b + 1, 1);                          // device id
    b[3] = 0;                                 // name length: none
    put16(b + 4, sizeof(HID_KEYBOARD_DESC));
    memcpy(b + 6, HID_KEYBOARD_DESC, sizeof(HID_KEYBOARD_DESC));
    send_ctrl_(b, sizeof(b));
}

bool ScrcpyReceiver::send_display_power(bool on) {
    if (!control_ready()) return false;
    const uint8_t b[2] = { MSG_SET_DISPLAY_POWER, static_cast<uint8_t>(on ? 1 : 0) };
    return send_ctrl_(b, sizeof(b));
}

} // namespace opm::android

#endif // ENABLE_ANDROID
