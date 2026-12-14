#include "../core/siano_tuner.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <io.h>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::atomic<bool> g_stop_requested{false};

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT ||
        ctrl_type == CTRL_CLOSE_EVENT) {
        g_stop_requested.store(true);
        return TRUE;
    }
    return FALSE;
}

std::wstring GetExeDirectory() {
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    std::wstring path(buf, len);
    size_t pos = path.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? std::wstring() : path.substr(0, pos);
}

void PrintUsage() {
    std::wcerr
        << L"PX-S1UD WinUSB User-Space Driver CLI\n"
        << L"Usage:\n"
        << L"  px_s1ud_cli.exe --list\n"
        << L"  px_s1ud_cli.exe --info [-d INDEX] [-F FIRMWARE] [-c CH | -f HZ]\n"
        << L"  px_s1ud_cli.exe --scan [-d INDEX] [-F FIRMWARE] [--timeout MS]\n"
        << L"  px_s1ud_cli.exe --monitor -c <CH|T27|C13> [-t SEC] [-d INDEX] [--stall-ms MS] [--no-recover]\n"
        << L"  px_s1ud_cli.exe -c <CH|T27|C13> [-t SEC] [-o FILE|-] [-p PID] [-d INDEX] [-F FIRMWARE]\n"
        << L"  px_s1ud_cli.exe -f <FREQ_HZ>    [-t SEC] [-o FILE|-] [-p PID] [-d INDEX] [-F FIRMWARE]\n\n"
        << L"Options:\n"
        << L"  -l, --list            List connected PX-S1UD / Siano RIO devices and firmware status\n"
        << L"      --info            Initialize tuner, show firmware version and optional channel signal\n"
        << L"      --scan            Scan UHF 13ch..62ch and report locked channels with C/N ratio\n"
        << L"      --monitor         Monitor lock, C/N, bitrate, TEI/CC errors, and channel-loss recovery\n"
        << L"  -c, --channel <CH>    Channel: UHF 13..62 (or T13..T62) or CATV C13..C63\n"
        << L"  -f, --freq <HZ>       Frequency in Hz (mutually exclusive with -c)\n"
        << L"  -t, --time <SEC>      Duration in seconds (omit for continuous until Ctrl+C)\n"
        << L"  -o, --output <PATH>   Output MPEG-TS file path ('-' or omit for stdout)\n"
        << L"  -d, --device <INDEX>  Device index (0-based; default: first available WinUSB device)\n"
        << L"  -F, --firmware <PATH> Path to isdbt_rio.inp (default: auto-search)\n"
        << L"  -p, --pid <PID>       PID filter (dec or 0xHEX; repeatable; default: 0x2000 catch-all)\n"
        << L"      --timeout <MS>    Lock wait timeout in ms (default: 5000, scan default: 1200)\n"
        << L"      --stall-ms <MS>   Channel-loss stall threshold in ms (default: 3000)\n"
        << L"      --no-recover      Detect and log channel loss without auto re-tune\n"
        << L"  -v, --verbose         Print Siano control protocol traces to stderr\n"
        << L"  -h, --help            Show this help\n";
}

bool ParseChannelArg(const std::wstring& arg, uint32_t& out_freq_hz, std::wstring& out_label) {
    if (arg.empty()) {
        return false;
    }
    wchar_t first = static_cast<wchar_t>(towupper(arg[0]));
    if (first == L'C') {
        unsigned long ch = wcstoul(arg.c_str() + 1, nullptr, 10);
        if (!px_s1ud::CatvChannelToFrequencyHz(static_cast<uint32_t>(ch), out_freq_hz)) {
            return false;
        }
        out_label = L"C" + std::to_wstring(ch) + L"ch";
        return true;
    }
    const wchar_t* num_ptr = (first == L'T') ? (arg.c_str() + 1) : arg.c_str();
    unsigned long ch = wcstoul(num_ptr, nullptr, 10);
    if (!px_s1ud::UhfChannelToFrequencyHz(static_cast<uint32_t>(ch), out_freq_hz)) {
        return false;
    }
    out_label = std::to_wstring(ch) + L"ch";
    return true;
}

size_t CountTsSyncPackets(const uint8_t* data, size_t len) {
    size_t count = 0;
    for (size_t i = 0; i + 188 <= len; ) {
        if (data[i] == 0x47 && (i + 188 == len || data[i + 188] == 0x47)) {
            count++;
            i += 188;
        } else {
            i++;
        }
    }
    return count;
}

struct TsStreamAnalyzer {
    std::array<int8_t, 8192> last_cc;
    uint64_t packets = 0;
    uint64_t tei_errors = 0;
    uint64_t cc_errors = 0;
    uint64_t sync_errors = 0;
    std::vector<uint8_t> carry;

    TsStreamAnalyzer() { last_cc.fill(-1); }

    void Feed(const uint8_t* data, size_t len) {
        if (!data || len == 0) return;
        const uint8_t* ptr = data;
        size_t total = len;
        if (!carry.empty()) {
            carry.insert(carry.end(), data, data + len);
            ptr = carry.data();
            total = carry.size();
        }
        size_t i = 0;
        while (i + 188 <= total) {
            if (ptr[i] != 0x47) {
                sync_errors++;
                i++;
                continue;
            }
            packets++;
            const uint8_t b1 = ptr[i + 1];
            const uint8_t b2 = ptr[i + 2];
            const uint8_t b3 = ptr[i + 3];
            if ((b1 & 0x80) != 0) {
                tei_errors++;
            } else {
                uint16_t pid = static_cast<uint16_t>(((b1 & 0x1F) << 8) | b2);
                if (pid != 0x1FFF) { // Ignore null stuffing PID
                    bool has_payload = (b3 & 0x10) != 0;
                    bool discont = false;
                    if ((b3 & 0x20) != 0 && ptr[i + 4] > 0) {
                        discont = (ptr[i + 5] & 0x80) != 0;
                    }
                    int8_t cc = static_cast<int8_t>(b3 & 0x0F);
                    if (has_payload && !discont && last_cc[pid] >= 0) {
                        int8_t expected = static_cast<int8_t>((last_cc[pid] + 1) & 0x0F);
                        if (cc != expected && cc != last_cc[pid]) {
                            cc_errors++;
                        }
                    }
                    if (has_payload) {
                        last_cc[pid] = cc;
                    }
                }
            }
            i += 188;
        }
        if (i < total) {
            std::vector<uint8_t> rem(ptr + i, ptr + total);
            carry = std::move(rem);
        } else {
            carry.clear();
        }
    }
};

std::wstring CurrentTimeStamp() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    std::wostringstream oss;
    oss << std::setfill(L'0')
        << std::setw(2) << st.wHour << L":"
        << std::setw(2) << st.wMinute << L":"
        << std::setw(2) << st.wSecond;
    return oss.str();
}

int RunList(const std::wstring& explicit_fw, const std::wstring& exe_dir) {
    auto devices = px_s1ud::SianoTuner::EnumerateDevices();
    std::wstring fw = px_s1ud::SianoTuner::ResolveFirmwarePath(explicit_fw, exe_dir);

    std::wcout << L"Detected PX-S1UD / Siano RIO devices: " << devices.size() << L"\n";
    for (size_t i = 0; i < devices.size(); ++i) {
        const auto& d = devices[i];
        std::wcout << L"  [" << i << L"] " << d.model_name
                   << L" (VID:" << std::hex << std::uppercase << std::setw(4) << std::setfill(L'0') << d.vendor_id
                   << L" PID:" << std::setw(4) << std::setfill(L'0') << d.product_id << std::dec << L")\n"
                   << L"      Instance : " << d.instance_id << L"\n"
                   << L"      Location : " << (d.location_info.empty() ? L"-" : d.location_info) << L"\n"
                   << L"      Service  : " << (d.service_name.empty() ? L"(none)" : d.service_name)
                   << L" -> " << (d.is_winusb_bound && d.has_device_path ? L"READY (WinUSB)" : L"NEEDS WinUSB") << L"\n";
    }
    std::wcout << L"Firmware (isdbt_rio.inp): " << (fw.empty() ? L"NOT FOUND" : fw) << L"\n";
    return 0;
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    bool mode_list = false;
    bool mode_info = false;
    bool mode_scan = false;
    bool mode_monitor = false;
    bool has_channel = false;
    bool has_freq = false;
    bool has_time = false;
    bool has_timeout = false;
    bool no_recover = false;
    bool verbose = false;

    std::wstring channel_str;
    uint32_t freq_hz = 0;
    std::wstring channel_label;
    uint32_t duration_sec = 0;
    uint32_t lock_timeout_ms = 5000;
    uint32_t stall_timeout_ms = 3000;
    int device_index = -1;
    std::wstring firmware_path;
    std::wstring output_path;
    std::vector<uint16_t> pids;

    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        auto need_val = [&](const wchar_t* name) -> const wchar_t* {
            if (i + 1 >= argc) {
                std::wcerr << L"Missing value for " << name << L"\n";
                return nullptr;
            }
            return argv[++i];
        };

        if (arg == L"-h" || arg == L"--help") {
            PrintUsage();
            return 0;
        } else if (arg == L"-l" || arg == L"--list") {
            mode_list = true;
        } else if (arg == L"--info") {
            mode_info = true;
        } else if (arg == L"--scan") {
            mode_scan = true;
        } else if (arg == L"--monitor") {
            mode_monitor = true;
        } else if (arg == L"--no-recover") {
            no_recover = true;
        } else if (arg == L"-v" || arg == L"--verbose") {
            verbose = true;
        } else if (arg == L"-c" || arg == L"--channel") {
            const wchar_t* v = need_val(L"--channel");
            if (!v) return 2;
            channel_str = v;
            has_channel = true;
        } else if (arg == L"-f" || arg == L"--freq") {
            const wchar_t* v = need_val(L"--freq");
            if (!v) return 2;
            freq_hz = static_cast<uint32_t>(wcstoul(v, nullptr, 10));
            channel_label = std::to_wstring(freq_hz) + L" Hz";
            has_freq = true;
        } else if (arg == L"-t" || arg == L"--time") {
            const wchar_t* v = need_val(L"--time");
            if (!v) return 2;
            duration_sec = static_cast<uint32_t>(wcstoul(v, nullptr, 10));
            has_time = true;
        } else if (arg == L"-o" || arg == L"--output") {
            const wchar_t* v = need_val(L"--output");
            if (!v) return 2;
            output_path = v;
        } else if (arg == L"-d" || arg == L"--device") {
            const wchar_t* v = need_val(L"--device");
            if (!v) return 2;
            device_index = static_cast<int>(wcstol(v, nullptr, 10));
        } else if (arg == L"-F" || arg == L"--firmware") {
            const wchar_t* v = need_val(L"--firmware");
            if (!v) return 2;
            firmware_path = v;
        } else if (arg == L"-p" || arg == L"--pid") {
            const wchar_t* v = need_val(L"--pid");
            if (!v) return 2;
            unsigned long pid = wcstoul(v, nullptr, 0);
            if (pid > 0x2000) {
                std::wcerr << L"Invalid PID: " << v << L"\n";
                return 2;
            }
            pids.push_back(static_cast<uint16_t>(pid));
        } else if (arg == L"--timeout") {
            const wchar_t* v = need_val(L"--timeout");
            if (!v) return 2;
            lock_timeout_ms = static_cast<uint32_t>(wcstoul(v, nullptr, 10));
            has_timeout = true;
        } else if (arg == L"--stall-ms") {
            const wchar_t* v = need_val(L"--stall-ms");
            if (!v) return 2;
            stall_timeout_ms = static_cast<uint32_t>(wcstoul(v, nullptr, 10));
        } else {
            std::wcerr << L"Unknown argument: " << arg << L"\n";
            PrintUsage();
            return 2;
        }
    }

    const std::wstring exe_dir = GetExeDirectory();
    if (mode_list) {
        return RunList(firmware_path, exe_dir);
    }

    if (has_channel && has_freq) {
        std::wcerr << L"--channel and --freq are mutually exclusive.\n";
        return 2;
    }
    if (has_channel) {
        if (!ParseChannelArg(channel_str, freq_hz, channel_label)) {
            std::wcerr << L"Invalid channel: " << channel_str << L"\n";
            return 2;
        }
    }

    if (!mode_info && !mode_scan && !mode_monitor && !has_channel && !has_freq) {
        PrintUsage();
        return 2;
    }
    if (mode_monitor && !has_channel && !has_freq) {
        std::wcerr << L"--monitor requires -c <CH> or -f <HZ>.\n";
        return 2;
    }

    px_s1ud::SianoTuner tuner;
    px_s1ud::TunerOpenOptions opts;
    opts.device_index = device_index;
    opts.firmware_path = firmware_path;
    opts.module_dir = exe_dir;
    opts.watchdog.enabled = (!mode_scan && !mode_info);
    opts.watchdog.auto_recover = !no_recover;
    opts.watchdog.stall_timeout_ms = stall_timeout_ms;
    opts.verbose = verbose;
    opts.log_callback = [](const std::wstring& msg) {
        std::wcerr << L"[" << CurrentTimeStamp() << L"] " << msg << L"\n";
    };

    std::wstring err;
    if (!tuner.Open(opts, err)) {
        std::wcerr << L"Error opening tuner: " << err << L"\n";
        return 3;
    }

    const auto& ver = tuner.VersionInfo();
    std::wcerr << L"Opened: " << tuner.DeviceInfo().model_name
               << L" [" << tuner.DeviceInfo().instance_id << L"]\n"
               << L"Chip: 0x" << std::hex << std::uppercase << ver.chip_model << std::dec
               << L", Mode: " << ver.current_mode()
               << L", App: " << static_cast<int>(ver.app_major) << L"."
               << static_cast<int>(ver.app_minor) << L"." << static_cast<int>(ver.app_patch)
               << L", ROM: " << ((ver.rom_version >> 8) & 0xFF) << L"." << (ver.rom_version & 0xFF)
               << L"\n";

    if (mode_scan) {
        uint32_t scan_timeout = has_timeout ? lock_timeout_ms : 1200;
        std::wcout << L"Scanning UHF 13ch..62ch (timeout=" << scan_timeout << L" ms/ch)...\n";
        int found = 0;
        for (uint32_t ch = 13; ch <= 62 && !g_stop_requested.load(); ++ch) {
            uint32_t f = 0;
            px_s1ud::UhfChannelToFrequencyHz(ch, f);
            bool locked = false;
            std::wstring tune_err;
            std::vector<uint16_t> empty_pids;
            if (!tuner.TuneFrequencyHz(f, scan_timeout, empty_pids, locked, tune_err)) {
                std::wcerr << L"  " << ch << L"ch: tune error: " << tune_err << L"\n";
                return 1;
            }
            if (locked) {
                px_s1ud::SmsSignalStats st{};
                for (int attempt = 0; attempt < 5; ++attempt) {
                    tuner.QueryStatsSync(500, st);
                    if (st.snr_db > 0.0f) break;
                    Sleep(150);
                }
                std::wcout << L"  [LOCKED] UHF " << std::setw(2) << ch << L"ch ("
                           << f << L" Hz)  C/N=" << std::fixed << std::setprecision(2) << st.snr_db
                           << L" dB  PWR=" << st.in_band_pwr_dbm << L" dBm  RSSI=" << st.rssi_dbm << L" dBm\n";
                found++;
            }
        }
        std::wcout << L"Scan complete. Locked channels: " << found << L"\n";
        return 0;
    }

    if (mode_info) {
        if (has_channel || has_freq) {
            bool locked = false;
            if (!tuner.TuneFrequencyHz(freq_hz, lock_timeout_ms, pids, locked, err)) {
                std::wcerr << L"Tune error: " << err << L"\n";
                return 5;
            }
            px_s1ud::SmsSignalStats st{};
            for (int attempt = 0; attempt < 6; ++attempt) {
                tuner.QueryStatsSync(1000, st);
                if (!locked || st.snr_db > 0.0f) break;
                Sleep(150);
            }
            std::wcout << L"Channel : " << channel_label << L" (" << freq_hz << L" Hz)\n"
                       << L"Locked  : " << (locked ? L"YES" : L"NO") << L"\n"
                       << L"C/N     : " << std::fixed << std::setprecision(2) << st.snr_db << L" dB\n"
                       << L"InBand  : " << st.in_band_pwr_dbm << L" dBm\n"
                       << L"RSSI    : " << st.rssi_dbm << L" dBm\n"
                       << L"Offset  : " << st.carrier_offset_hz << L" Hz\n";
        }
        return 0;
    }

    if (mode_monitor) {
        bool locked = false;
        if (!tuner.TuneFrequencyHz(freq_hz, lock_timeout_ms, pids, locked, err)) {
            std::wcerr << L"Tune failed: " << err << L"\n";
            return 5;
        }
        std::wcout << L"Monitoring " << channel_label << L" (" << freq_hz << L" Hz) on "
                   << tuner.DeviceInfo().instance_id
                   << L" [Watchdog=ON, AutoRecover=" << (no_recover ? L"OFF" : L"ON")
                   << L", StallThreshold=" << stall_timeout_ms << L"ms]\n";

        TsStreamAnalyzer analyzer;
        auto start_time = std::chrono::steady_clock::now();
        auto last_report = start_time;
        uint64_t prev_bytes = 0;
        std::vector<uint8_t> chunk;

        while (!g_stop_requested.load()) {
            auto now = std::chrono::steady_clock::now();
            if (has_time) {
                auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - start_time).count();
                if (elapsed >= static_cast<long long>(duration_sec)) {
                    break;
                }
            }

            DWORD wait_rc = tuner.WaitTsStream(200);
            if (wait_rc == WAIT_OBJECT_0) {
                while (tuner.PopTsChunk(chunk)) {
                    if (!chunk.empty()) {
                        analyzer.Feed(chunk.data(), chunk.size());
                    }
                }
            }

            now = std::chrono::steady_clock::now();
            auto since_report = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_report).count();
            if (since_report >= 1000) {
                auto h = tuner.GetHealthSnapshot();
                uint64_t delta_bytes = h.total_ts_bytes - prev_bytes;
                prev_bytes = h.total_ts_bytes;
                double mbps = (static_cast<double>(delta_bytes) * 8.0) / (static_cast<double>(since_report) * 1000.0);

                std::wcout << L"[" << CurrentTimeStamp() << L"] "
                           << L"ch=" << channel_label
                           << L" LOCK=" << (h.demod_locked ? L"YES" : L"NO ")
                           << L" C/N=" << std::fixed << std::setprecision(1) << std::setw(4) << h.snr_db << L"dB"
                           << L" PWR=" << h.in_band_pwr_dbm << L"dBm"
                           << L" Rate=" << std::setprecision(2) << std::setw(5) << mbps << L"Mbps"
                           << L" TEI=" << analyzer.tei_errors
                           << L" CC=" << analyzer.cc_errors
                           << L" Drops=" << h.ts_drops
                           << L" Stalls=" << h.stall_events
                           << L" Recov=" << h.recovery_successes << L"/" << h.recovery_attempts
                           << L"\n" << std::flush;
                last_report = now;
            }
        }

        auto h = tuner.GetHealthSnapshot();
        std::wcout << L"Summary: Packets=" << analyzer.packets
                   << L" TEI=" << analyzer.tei_errors
                   << L" CC=" << analyzer.cc_errors
                   << L" Drops=" << h.ts_drops
                   << L" Stalls=" << h.stall_events
                   << L" Recoveries=" << h.recovery_successes << L"/" << h.recovery_attempts << L"\n";
        return 0;
    }

    // Stream MPEG-TS mode
    bool locked = false;
    if (!tuner.TuneFrequencyHz(freq_hz, lock_timeout_ms, pids, locked, err)) {
        std::wcerr << L"Tune failed: " << err << L"\n";
        return 5;
    }
    if (!locked) {
        std::wcerr << L"Warning: demodulator did not lock on " << channel_label
                   << L" (" << freq_hz << L" Hz) within " << lock_timeout_ms << L" ms.\n";
        return 5;
    }

    px_s1ud::SmsSignalStats init_stats{};
    if (tuner.QueryStatsSync(500, init_stats)) {
        std::wcerr << L"Locked " << channel_label << L" (" << freq_hz << L" Hz), C/N="
                   << std::fixed << std::setprecision(2) << init_stats.snr_db
                   << L" dB, PWR=" << init_stats.in_band_pwr_dbm << L" dBm\n";
    }

    const bool use_stdout = output_path.empty() || output_path == L"-";
    std::ofstream out_file;
    if (use_stdout) {
        _setmode(_fileno(stdout), _O_BINARY);
    } else {
        out_file.open(output_path, std::ios::binary | std::ios::trunc);
        if (!out_file) {
            std::wcerr << L"Cannot open output file: " << output_path << L"\n";
            return 1;
        }
    }

    auto start_time = std::chrono::steady_clock::now();
    std::vector<uint8_t> chunk;
    uint64_t written_bytes = 0;
    uint64_t sync_packets = 0;

    while (!g_stop_requested.load()) {
        if (has_time) {
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - start_time).count();
            if (elapsed >= static_cast<long long>(duration_sec)) {
                break;
            }
        }

        if (tuner.GetTransportError() != ERROR_SUCCESS) {
            std::wcerr << L"USB disconnected / transport error: " << tuner.GetTransportError() << L"\n";
            return 7;
        }

        DWORD wait_rc = tuner.WaitTsStream(200);
        if (wait_rc == WAIT_TIMEOUT) {
            continue;
        }
        if (wait_rc != WAIT_OBJECT_0) {
            break;
        }

        while (tuner.PopTsChunk(chunk)) {
            if (chunk.empty()) continue;
            if (use_stdout) {
                if (std::fwrite(chunk.data(), 1, chunk.size(), stdout) != chunk.size()) {
                    g_stop_requested.store(true);
                    break;
                }
            } else {
                out_file.write(reinterpret_cast<const char*>(chunk.data()),
                               static_cast<std::streamsize>(chunk.size()));
                if (!out_file) {
                    std::wcerr << L"Write error on output file.\n";
                    return 1;
                }
            }
            written_bytes += chunk.size();
            sync_packets += CountTsSyncPackets(chunk.data(), chunk.size());
        }
    }

    if (use_stdout) {
        std::fflush(stdout);
    } else {
        out_file.flush();
    }

    uint64_t drops = tuner.GetDropCount();
    std::wcerr << L"Finished. Bytes=" << written_bytes
               << L", SyncPackets=" << sync_packets
               << L", Drops=" << drops << L"\n";
    return drops > 0 ? 8 : 0;
}
