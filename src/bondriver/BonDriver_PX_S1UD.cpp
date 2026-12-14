#include "BonDriver_PX_S1UD.h"

#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace {

HMODULE g_module_handle = nullptr;

std::wstring GetModuleFilePath(HMODULE mod) {
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD len = GetModuleFileNameW(mod, buf, static_cast<DWORD>(std::size(buf)));
    return std::wstring(buf, len);
}

std::wstring GetDirectoryPart(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return {};
    }
    return path.substr(0, pos);
}

std::wstring ReplaceExtension(const std::wstring& path, const std::wstring& new_ext) {
    size_t dot = path.find_last_of(L'.');
    size_t sep = path.find_last_of(L"\\/");
    if (dot != std::wstring::npos && (sep == std::wstring::npos || dot > sep)) {
        return path.substr(0, dot) + new_ext;
    }
    return path + new_ext;
}

std::wstring ReadIniString(const std::wstring& ini, const wchar_t* section,
                           const wchar_t* key, const wchar_t* def_val) {
    wchar_t buf[1024] = {};
    GetPrivateProfileStringW(section, key, def_val, buf,
                             static_cast<DWORD>(std::size(buf)), ini.c_str());
    return std::wstring(buf);
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID /*lpvReserved*/) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_module_handle = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

extern "C" __declspec(dllexport) IBonDriver* CreateBonDriver(void) {
    return new CBonDriverPxS1ud(g_module_handle);
}

CBonDriverPxS1ud::CBonDriverPxS1ud(HMODULE module_handle)
    : module_handle_(module_handle),
      tuner_name_(L"PX-S1UD (WinUSB)") {
    std::wstring dll_path = GetModuleFilePath(module_handle_);
    module_dir_ = GetDirectoryPart(dll_path);
    ini_path_ = ReplaceExtension(dll_path, L".ini");
    LoadConfig();
    BuildChannelTable();
}

CBonDriverPxS1ud::~CBonDriverPxS1ud() {
    CloseTuner();
}

void CBonDriverPxS1ud::LoadConfig() {
    if (ini_path_.empty() || GetFileAttributesW(ini_path_.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return;
    }
    const wchar_t* sec = L"Settings";
    config_.device_index = static_cast<int>(GetPrivateProfileIntW(sec, L"DeviceIndex", -1, ini_path_.c_str()));
    config_.device_instance_filter = ReadIniString(ini_path_, sec, L"DeviceInstanceFilter", L"");
    config_.firmware_path = ReadIniString(ini_path_, sec, L"FirmwarePath", L"");
    config_.lock_timeout_ms = static_cast<uint32_t>(GetPrivateProfileIntW(sec, L"LockTimeoutMs", 2000, ini_path_.c_str()));
    UINT slots = GetPrivateProfileIntW(sec, L"TsQueueSlots", 512, ini_path_.c_str());
    config_.ts_queue_slots = (slots >= 64 && slots <= 4096) ? static_cast<size_t>(slots) : 512;
    config_.enable_catv_space = GetPrivateProfileIntW(sec, L"EnableCatvSpace", 1, ini_path_.c_str()) != 0;
    config_.watchdog_enabled = GetPrivateProfileIntW(sec, L"WatchdogEnabled", 1, ini_path_.c_str()) != 0;
    config_.auto_recover = GetPrivateProfileIntW(sec, L"AutoRecover", 1, ini_path_.c_str()) != 0;
    UINT stall_ms = GetPrivateProfileIntW(sec, L"StallTimeoutMs", 3000, ini_path_.c_str());
    config_.stall_timeout_ms = (stall_ms >= 1000 && stall_ms <= 60000) ? static_cast<uint32_t>(stall_ms) : 3000;
    config_.log_file = ReadIniString(ini_path_, sec, L"LogFile", L"");
    config_.debug_log = GetPrivateProfileIntW(sec, L"DebugLog", 0, ini_path_.c_str()) != 0;

    if (!config_.log_file.empty()) {
        if (config_.log_file.find(L':') == std::wstring::npos &&
            config_.log_file[0] != L'\\' && config_.log_file[0] != L'/' && !module_dir_.empty()) {
            resolved_log_path_ = module_dir_ + L"\\" + config_.log_file;
        } else {
            resolved_log_path_ = config_.log_file;
        }
    }
}

void CBonDriverPxS1ud::BuildChannelTable() {
    spaces_.clear();

    // Space 0: Terrestrial UHF (13ch .. 62ch)
    {
        TuningSpace uhf;
        uhf.name = L"UHF";
        for (uint32_t ch = 13; ch <= 62; ++ch) {
            uint32_t freq_hz = 0;
            if (px_s1ud::UhfChannelToFrequencyHz(ch, freq_hz)) {
                ChannelEntry entry;
                entry.name = std::to_wstring(ch) + L"ch";
                entry.frequency_hz = freq_hz;
                uhf.channels.push_back(std::move(entry));
            }
        }
        spaces_.push_back(std::move(uhf));
    }

    // Space 1: CATV (C13 .. C63)
    if (config_.enable_catv_space) {
        TuningSpace catv;
        catv.name = L"CATV";
        for (uint32_t ch = 13; ch <= 63; ++ch) {
            uint32_t freq_hz = 0;
            if (px_s1ud::CatvChannelToFrequencyHz(ch, freq_hz)) {
                ChannelEntry entry;
                entry.name = L"C" + std::to_wstring(ch) + L"ch";
                entry.frequency_hz = freq_hz;
                catv.channels.push_back(std::move(entry));
            }
        }
        spaces_.push_back(std::move(catv));
    }
}

void CBonDriverPxS1ud::WriteLog(const std::wstring& msg) const {
    if (!config_.debug_log && resolved_log_path_.empty()) {
        return;
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);
    std::wostringstream line;
    line << std::setfill(L'0')
         << std::setw(4) << st.wYear << L"-" << std::setw(2) << st.wMonth << L"-" << std::setw(2) << st.wDay
         << L" " << std::setw(2) << st.wHour << L":" << std::setw(2) << st.wMinute << L":" << std::setw(2) << st.wSecond
         << L"." << std::setw(3) << st.wMilliseconds
         << L" [PID:" << GetCurrentProcessId() << L"] " << msg << L"\n";
    std::wstring formatted = line.str();

    if (config_.debug_log) {
        std::wstring dbg = L"[BonDriver_PX_S1UD_WinUSB] " + formatted;
        OutputDebugStringW(dbg.c_str());
    }

    if (!resolved_log_path_.empty()) {
        std::lock_guard<std::mutex> lock(log_mutex_);
        int utf8_len = WideCharToMultiByte(CP_UTF8, 0, formatted.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (utf8_len > 1) {
            std::string utf8(static_cast<size_t>(utf8_len - 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, formatted.c_str(), -1, utf8.data(), utf8_len, nullptr, nullptr);
            std::ofstream ofs(resolved_log_path_, std::ios::binary | std::ios::app);
            if (ofs) {
                ofs.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
            }
        }
    }
}

const BOOL CBonDriverPxS1ud::OpenTuner(void) {
    std::lock_guard<std::mutex> lock(api_mutex_);
    if (tuner_.IsOpen()) {
        return TRUE;
    }

    px_s1ud::TunerOpenOptions opts;
    opts.device_index = config_.device_index;
    opts.instance_id_filter = config_.device_instance_filter;
    opts.firmware_path = config_.firmware_path;
    opts.module_dir = module_dir_;
    opts.ts_queue_slots = config_.ts_queue_slots;
    opts.watchdog.enabled = config_.watchdog_enabled;
    opts.watchdog.auto_recover = config_.auto_recover;
    opts.watchdog.stall_timeout_ms = config_.stall_timeout_ms;
    opts.verbose = config_.debug_log;
    if (config_.debug_log || !resolved_log_path_.empty()) {
        opts.log_callback = [this](const std::wstring& m) { WriteLog(m); };
    }

    std::wstring err;
    if (!tuner_.Open(opts, err)) {
        WriteLog(L"OpenTuner failed: " + err);
        return FALSE;
    }

    cur_space_ = 0xFFFFFFFFu;
    cur_channel_ = 0xFFFFFFFFu;
    tuner_name_ = tuner_.DeviceInfo().model_name + L" (WinUSB)";
    WriteLog(L"OpenTuner succeeded: " + tuner_.DeviceInfo().instance_id +
             L" (Watchdog=" + (config_.watchdog_enabled ? L"ON" : L"OFF") +
             L", AutoRecover=" + (config_.auto_recover ? L"ON" : L"OFF") + L")");
    return TRUE;
}

void CBonDriverPxS1ud::CloseTuner(void) {
    std::lock_guard<std::mutex> lock(api_mutex_);
    if (tuner_.IsOpen()) {
        auto h = tuner_.GetHealthSnapshot();
        std::wostringstream oss;
        oss << L"CloseTuner: " << tuner_.DeviceInfo().instance_id
            << L" total_bytes=" << h.total_ts_bytes
            << L" drops=" << h.ts_drops
            << L" stalls=" << h.stall_events
            << L" recoveries=" << h.recovery_successes << L"/" << h.recovery_attempts;
        WriteLog(oss.str());
    }
    tuner_.Close();
    cur_space_ = 0xFFFFFFFFu;
    cur_channel_ = 0xFFFFFFFFu;
    std::lock_guard<std::mutex> slock(stream_mutex_);
    last_ts_chunk_.clear();
}

const BOOL CBonDriverPxS1ud::SetChannel(const BYTE bCh) {
    // IBonDriver v1 legacy API: map index directly to Space 0 (UHF)
    return SetChannel(0, static_cast<DWORD>(bCh));
}

const BOOL CBonDriverPxS1ud::SetChannel(const DWORD dwSpace, const DWORD dwChannel) {
    std::lock_guard<std::mutex> lock(api_mutex_);
    if (!tuner_.IsOpen()) {
        return FALSE;
    }
    if (dwSpace >= spaces_.size()) {
        return FALSE;
    }
    const auto& space = spaces_[dwSpace];
    if (dwChannel >= space.channels.size()) {
        return FALSE;
    }

    const auto& ch = space.channels[dwChannel];
    bool locked = false;
    std::wstring err;
    std::vector<uint16_t> catch_all_pids; // empty = 0x2000 catch-all
    if (!tuner_.TuneFrequencyHz(ch.frequency_hz, config_.lock_timeout_ms, catch_all_pids, locked, err)) {
        WriteLog(L"SetChannel failed (" + ch.name + L"): " + err);
        return FALSE;
    }

    cur_space_ = dwSpace;
    cur_channel_ = dwChannel;
    {
        std::lock_guard<std::mutex> slock(stream_mutex_);
        last_ts_chunk_.clear();
    }

    if (config_.debug_log || !resolved_log_path_.empty()) {
        std::wostringstream oss;
        oss << L"Tuned " << space.name << L" " << ch.name
            << L" (" << ch.frequency_hz << L" Hz) on " << tuner_.DeviceInfo().instance_id
            << L" locked=" << (locked ? L"yes" : L"no");
        WriteLog(oss.str());
    }
    return TRUE;
}

const float CBonDriverPxS1ud::GetSignalLevel(void) {
    if (!tuner_.IsOpen()) {
        return 0.0f;
    }
    return tuner_.GetSignalLevelDb();
}

const DWORD CBonDriverPxS1ud::WaitTsStream(const DWORD dwTimeOut) {
    if (!tuner_.IsOpen()) {
        return WAIT_ABANDONED;
    }
    return tuner_.WaitTsStream(dwTimeOut);
}

const DWORD CBonDriverPxS1ud::GetReadyCount(void) {
    if (!tuner_.IsOpen()) {
        return 0;
    }
    return static_cast<DWORD>(tuner_.GetReadyChunkCount());
}

const BOOL CBonDriverPxS1ud::GetTsStream(BYTE* pDst, DWORD* pdwSize, DWORD* pdwRemain) {
    if (!pDst || !pdwSize || !tuner_.IsOpen()) {
        if (pdwSize) *pdwSize = 0;
        if (pdwRemain) *pdwRemain = 0;
        return FALSE;
    }

    std::lock_guard<std::mutex> slock(stream_mutex_);
    size_t remain = 0;
    if (!tuner_.PopTsChunk(last_ts_chunk_, &remain) || last_ts_chunk_.empty()) {
        *pdwSize = 0;
        if (pdwRemain) *pdwRemain = 0;
        return FALSE;
    }

    std::memcpy(pDst, last_ts_chunk_.data(), last_ts_chunk_.size());
    *pdwSize = static_cast<DWORD>(last_ts_chunk_.size());
    if (pdwRemain) *pdwRemain = static_cast<DWORD>(remain);
    return TRUE;
}

const BOOL CBonDriverPxS1ud::GetTsStream(BYTE** ppDst, DWORD* pdwSize, DWORD* pdwRemain) {
    if (!ppDst || !pdwSize || !tuner_.IsOpen()) {
        if (ppDst) *ppDst = nullptr;
        if (pdwSize) *pdwSize = 0;
        if (pdwRemain) *pdwRemain = 0;
        return FALSE;
    }

    std::lock_guard<std::mutex> slock(stream_mutex_);
    size_t remain = 0;
    if (!tuner_.PopTsChunk(last_ts_chunk_, &remain) || last_ts_chunk_.empty()) {
        *ppDst = nullptr;
        *pdwSize = 0;
        if (pdwRemain) *pdwRemain = 0;
        return FALSE;
    }

    *ppDst = last_ts_chunk_.data();
    *pdwSize = static_cast<DWORD>(last_ts_chunk_.size());
    if (pdwRemain) *pdwRemain = static_cast<DWORD>(remain);
    return TRUE;
}

void CBonDriverPxS1ud::PurgeTsStream(void) {
    tuner_.PurgeTsStream();
}

LPCTSTR CBonDriverPxS1ud::GetTunerName(void) {
    return tuner_name_.c_str();
}

const BOOL CBonDriverPxS1ud::IsTunerOpening(void) {
    return tuner_.IsOpen() ? TRUE : FALSE;
}

LPCTSTR CBonDriverPxS1ud::EnumTuningSpace(const DWORD dwSpace) {
    if (dwSpace >= spaces_.size()) {
        return nullptr;
    }
    return spaces_[dwSpace].name.c_str();
}

LPCTSTR CBonDriverPxS1ud::EnumChannelName(const DWORD dwSpace, const DWORD dwChannel) {
    if (dwSpace >= spaces_.size()) {
        return nullptr;
    }
    const auto& space = spaces_[dwSpace];
    if (dwChannel >= space.channels.size()) {
        return nullptr;
    }
    return space.channels[dwChannel].name.c_str();
}

const DWORD CBonDriverPxS1ud::GetCurSpace(void) {
    return cur_space_;
}

const DWORD CBonDriverPxS1ud::GetCurChannel(void) {
    return cur_channel_;
}

void CBonDriverPxS1ud::Release(void) {
    delete this;
}
