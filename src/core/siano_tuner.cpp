#include "siano_tuner.h"

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <sstream>

namespace px_s1ud {

namespace {

constexpr uint32_t kControlTimeoutMs = 5000;
constexpr uint32_t kWriteTimeoutMs = 1500;

bool FileExistsW(const std::wstring& path) {
    if (path.empty()) {
        return false;
    }
    DWORD attr = GetFileAttributesW(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

std::wstring ToUpperW(std::wstring s) {
    for (auto& ch : s) {
        ch = static_cast<wchar_t>(towupper(ch));
    }
    return s;
}

std::wstring Utf8ToWide(const char* s) {
    if (!s || !*s) {
        return {};
    }
    int len = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (len <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out.data(), len);
    return out;
}

std::wstring JoinPath(const std::wstring& dir, const std::wstring& sub) {
    if (dir.empty()) {
        return sub;
    }
    if (dir.back() == L'\\' || dir.back() == L'/') {
        return dir + sub;
    }
    return dir + L"\\" + sub;
}

} // namespace

// ============================================================================
// TsRingBuffer
// ============================================================================

TsRingBuffer::TsRingBuffer(size_t max_chunks, size_t max_chunk_bytes)
    : max_chunk_bytes_(max_chunk_bytes) {
    if (max_chunks == 0) {
        max_chunks = 256;
    }
    slots_.resize(max_chunks);
    for (auto& slot : slots_) {
        slot.data.resize(max_chunk_bytes_);
        slot.length = 0;
    }
    data_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    close_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

TsRingBuffer::~TsRingBuffer() {
    Close();
    if (data_event_) {
        CloseHandle(data_event_);
    }
    if (close_event_) {
        CloseHandle(close_event_);
    }
}

void TsRingBuffer::Push(const uint8_t* data, size_t length) {
    if (!data || length == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_ || discarding_) {
        return;
    }

    size_t offset = 0;
    while (offset < length) {
        size_t chunk = (std::min)(length - offset, max_chunk_bytes_);
        if (count_ == slots_.size()) {
            // Drop oldest or newest? Dropping newest avoids corrupting active reader slot,
            // and increments drop counter cleanly.
            drops_++;
            break;
        }
        Slot& slot = slots_[tail_];
        std::memcpy(slot.data.data(), data + offset, chunk);
        slot.length = chunk;
        tail_ = (tail_ + 1) % slots_.size();
        count_++;
        total_bytes_ += chunk;
        offset += chunk;
    }

    if (count_ > 0 && data_event_) {
        SetEvent(data_event_);
    }
}

bool TsRingBuffer::Pop(std::vector<uint8_t>& out, size_t* remaining_chunks) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (count_ == 0) {
        out.clear();
        if (remaining_chunks) *remaining_chunks = 0;
        return false;
    }
    Slot& slot = slots_[head_];
    out.assign(slot.data.data(), slot.data.data() + slot.length);
    head_ = (head_ + 1) % slots_.size();
    count_--;
    if (count_ == 0 && data_event_) {
        ResetEvent(data_event_);
    }
    if (remaining_chunks) *remaining_chunks = count_;
    return true;
}

bool TsRingBuffer::PopInto(uint8_t* dst, size_t dst_capacity, size_t& out_size, size_t* remaining_chunks) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (count_ == 0 || !dst || dst_capacity == 0) {
        out_size = 0;
        if (remaining_chunks) *remaining_chunks = count_;
        return false;
    }
    Slot& slot = slots_[head_];
    size_t to_copy = (std::min)(slot.length, dst_capacity);
    std::memcpy(dst, slot.data.data(), to_copy);
    out_size = to_copy;

    if (to_copy < slot.length) {
        // Keep remainder in front slot
        size_t rem = slot.length - to_copy;
        std::memmove(slot.data.data(), slot.data.data() + to_copy, rem);
        slot.length = rem;
    } else {
        head_ = (head_ + 1) % slots_.size();
        count_--;
    }

    if (count_ == 0 && data_event_) {
        ResetEvent(data_event_);
    }
    if (remaining_chunks) *remaining_chunks = count_;
    return true;
}

void TsRingBuffer::Purge() {
    std::lock_guard<std::mutex> lock(mutex_);
    head_ = 0;
    tail_ = 0;
    count_ = 0;
    if (data_event_) {
        ResetEvent(data_event_);
    }
}

void TsRingBuffer::SetDiscarding(bool discarding) {
    std::lock_guard<std::mutex> lock(mutex_);
    discarding_ = discarding;
    if (discarding_) {
        head_ = 0;
        tail_ = 0;
        count_ = 0;
        if (data_event_) {
            ResetEvent(data_event_);
        }
    }
}

void TsRingBuffer::Close() {
    std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
    if (close_event_) {
        SetEvent(close_event_);
    }
}

void TsRingBuffer::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    head_ = 0;
    tail_ = 0;
    count_ = 0;
    drops_ = 0;
    total_bytes_ = 0;
    discarding_ = false;
    closed_ = false;
    if (data_event_) {
        ResetEvent(data_event_);
    }
    if (close_event_) {
        ResetEvent(close_event_);
    }
}

DWORD TsRingBuffer::WaitForData(DWORD timeout_ms) {
    HANDLE handles[2] = { close_event_, data_event_ };
    DWORD rc = WaitForMultipleObjects(2, handles, FALSE, timeout_ms);
    if (rc == WAIT_OBJECT_0 + 1) {
        return WAIT_OBJECT_0;
    }
    if (rc == WAIT_OBJECT_0) {
        return WAIT_ABANDONED;
    }
    if (rc == WAIT_TIMEOUT) {
        return WAIT_TIMEOUT;
    }
    return WAIT_FAILED;
}

size_t TsRingBuffer::ReadyCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return count_;
}

uint64_t TsRingBuffer::DropCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return drops_;
}

uint64_t TsRingBuffer::TotalBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return total_bytes_;
}

// ============================================================================
// SianoTuner
// ============================================================================

SianoTuner::SianoTuner()
    : ts_ring_(std::make_unique<TsRingBuffer>(512, WinUsbTransport::kReadTransferSize)) {}

SianoTuner::~SianoTuner() {
    Close();
}

std::vector<UsbDeviceInfo> SianoTuner::EnumerateDevices() {
    return WinUsbTransport::EnumerateDevices();
}

std::wstring SianoTuner::ResolveFirmwarePath(const std::wstring& explicit_path,
                                             const std::wstring& module_dir) {
    std::vector<std::wstring> candidates;
    if (!explicit_path.empty()) {
        candidates.push_back(explicit_path);
        if (!module_dir.empty() && explicit_path.find(L':') == std::wstring::npos &&
            explicit_path[0] != L'\\' && explicit_path[0] != L'/') {
            candidates.push_back(JoinPath(module_dir, explicit_path));
        }
    }

    if (!module_dir.empty()) {
        candidates.push_back(JoinPath(module_dir, L"isdbt_rio.inp"));
        candidates.push_back(JoinPath(module_dir, L"firmware\\isdbt_rio.inp"));
    }

    candidates.push_back(L"isdbt_rio.inp");
    candidates.push_back(L"firmware\\isdbt_rio.inp");

    wchar_t win_dir[MAX_PATH] = {};
    if (GetWindowsDirectoryW(win_dir, MAX_PATH) > 0) {
        std::wstring wd(win_dir);
        // Check Sysnative first so 32-bit processes on 64-bit Windows can reach 64-bit System32\drivers
        candidates.push_back(JoinPath(wd, L"Sysnative\\drivers\\isdbt_rio.inp"));
        candidates.push_back(JoinPath(wd, L"System32\\drivers\\isdbt_rio.inp"));
    }

    for (const auto& path : candidates) {
        if (FileExistsW(path)) {
            return path;
        }
    }
    return {};
}

void SianoTuner::Log(const std::wstring& msg) const {
    if (log_callback_) {
        log_callback_(msg);
    }
}

bool SianoTuner::Open(const TunerOpenOptions& options, std::wstring& error_msg) {
    Close();

    verbose_ = options.verbose;
    log_callback_ = options.log_callback;
    watchdog_cfg_ = options.watchdog;
    transport_error_.store(ERROR_SUCCESS);
    pid_initialized_ = false;
    {
        std::lock_guard<std::mutex> lock(response_mutex_);
        response_counts_.fill(0);
        version_ = {};
        stats_ = {};
        locked_ = false;
    }
    {
        std::lock_guard<std::mutex> hlock(health_mutex_);
        tune_epoch_ = 0;
        tuned_frequency_hz_ = 0;
        tuned_pids_.clear();
        ever_locked_ = false;
        last_ts_rx_time_ = {};
        unlock_since_ = {};
        unlock_tracking_ = false;
        stall_events_ = 0;
        recovery_attempts_ = 0;
        recovery_successes_ = 0;
        consecutive_recoveries_ = 0;
    }

    if (options.ts_queue_slots > 0 && options.ts_queue_slots != 512) {
        ts_ring_ = std::make_unique<TsRingBuffer>(options.ts_queue_slots, WinUsbTransport::kReadTransferSize);
    } else {
        ts_ring_->Reset();
    }
    ts_ring_->SetDiscarding(true); // Discard until tuned

    auto devices = WinUsbTransport::EnumerateDevices();
    if (devices.empty()) {
        error_msg = L"PX-S1UD / Siano RIO USB device not found. Check USB connection.";
        return false;
    }

    // Filter candidate devices
    std::vector<UsbDeviceInfo> candidates;
    if (!options.instance_id_filter.empty()) {
        std::wstring needle = ToUpperW(options.instance_id_filter);
        for (const auto& d : devices) {
            if (ToUpperW(d.instance_id).find(needle) != std::wstring::npos ||
                ToUpperW(d.location_info).find(needle) != std::wstring::npos) {
                candidates.push_back(d);
            }
        }
        if (candidates.empty()) {
            error_msg = L"No PX-S1UD device matches filter: " + options.instance_id_filter;
            return false;
        }
    } else if (options.device_index >= 0) {
        if (static_cast<size_t>(options.device_index) >= devices.size()) {
            std::wostringstream oss;
            oss << L"Device index " << options.device_index << L" out of range (found " << devices.size() << L").";
            error_msg = oss.str();
            return false;
        }
        candidates.push_back(devices[static_cast<size_t>(options.device_index)]);
    } else {
        candidates = devices;
    }

    // Attempt to open first usable candidate
    bool opened = false;
    std::wstring last_open_err;
    for (const auto& cand : candidates) {
        if (!cand.is_winusb_bound) {
            std::wostringstream oss;
            oss << L"Device " << cand.instance_id
                << L" is bound to service '" << (cand.service_name.empty() ? L"(none)" : cand.service_name)
                << L"' instead of WinUSB. Run driver_setup\\install-winusb.ps1 (as Administrator) or Zadig to bind WinUSB.";
            last_open_err = oss.str();
            continue;
        }
        if (!cand.has_device_path) {
            last_open_err = L"WinUSB device interface path not found for " + cand.instance_id +
                            L". Re-apply WinUSB driver (DeviceInterfaceGUIDs missing).";
            continue;
        }

        std::wstring open_err;
        if (transport_.Open(cand.device_path, open_err)) {
            device_info_ = cand;
            opened = true;
            break;
        }
        last_open_err = open_err;
    }

    if (!opened) {
        error_msg = last_open_err.empty() ? L"Failed to open any PX-S1UD WinUSB device." : last_open_err;
        return false;
    }

    if (verbose_) {
        std::wostringstream oss;
        oss << L"[USB] Opened " << device_info_.instance_id
            << L" in_ep=0x" << std::hex << static_cast<int>(transport_.in_pipe_id())
            << L" out_ep=0x" << static_cast<int>(transport_.out_pipe_id())
            << std::dec << L" max_pkt=" << transport_.max_packet_size()
            << L" align=" << transport_.response_alignment();
        Log(oss.str());
    }

    // Start async Bulk IN ring before sending first control command
    bool reader_ok = transport_.StartAsyncReader(
        [this](const uint8_t* data, size_t len) { OnBulkInData(data, len); },
        [this](DWORD err) { OnTransportError(err); });
    if (!reader_ok) {
        transport_.Close();
        error_msg = L"Failed to start WinUSB async reader ring.";
        return false;
    }

    std::wstring fw_path = ResolveFirmwarePath(options.firmware_path, options.module_dir);
    loaded_firmware_path_ = fw_path;

    if (!EnsureIsdbtMode(fw_path, error_msg)) {
        Close();
        return false;
    }

    open_.store(true);
    if (watchdog_cfg_.enabled) {
        StartWatchdog();
    }
    return true;
}

void SianoTuner::Close() {
    StopWatchdog();
    open_.store(false);
    if (ts_ring_) {
        ts_ring_->Close();
    }
    transport_.Close();
    response_cv_.notify_all();
    pid_initialized_ = false;
}

bool SianoTuner::IsOpen() const {
    return open_.load() && transport_.IsOpen();
}

void SianoTuner::OnBulkInData(const uint8_t* data, size_t length) {
    SmsFrame frame{};
    if (!ParseSmsFrame(data, length, transport_.response_alignment(), frame)) {
        if (verbose_) {
            std::wostringstream oss;
            oss << L"[WARN] Invalid RX frame (" << length << L" bytes)";
            Log(oss.str());
        }
        return;
    }

    const uint8_t* payload = data + frame.payload_offset;
    const size_t payload_len = frame.payload_length;

    if (frame.type == static_cast<uint16_t>(SmsMsgType::DvbtBdaData)) {
        if (payload_len > 0 && ts_ring_) {
            ts_ring_->Push(payload, payload_len);
            auto now = std::chrono::steady_clock::now();
            std::lock_guard<std::mutex> hlock(health_mutex_);
            if (tuned_frequency_hz_ != 0) {
                last_ts_rx_time_ = now;
                ever_locked_ = true;
                consecutive_recoveries_ = 0;
                unlock_tracking_ = false;
            }
        }
        return;
    }

    if (verbose_) {
        std::wostringstream oss;
        oss << L"[RX] " << Utf8ToWide(SmsMsgTypeName(frame.type))
            << L"(" << frame.type << L") len=" << frame.length;
        Log(oss.str());
    }

    {
        std::lock_guard<std::mutex> lock(response_mutex_);
        if (frame.type < response_counts_.size()) {
            response_counts_[frame.type]++;
        }

        if (frame.type == static_cast<uint16_t>(SmsMsgType::GetVersionExRes)) {
            ParseVersionExPayload(payload, payload_len, version_);
        } else if (frame.type == static_cast<uint16_t>(SmsMsgType::GetStatisticsExRes) ||
                   frame.type == static_cast<uint16_t>(SmsMsgType::GetStatisticsRes)) {
            SmsSignalStats parsed{};
            if (ParseStatisticsPayload(frame.type, payload, payload_len, parsed)) {
                if (verbose_ && payload_len >= 44) {
                    const uint8_t* s = payload + (frame.type == static_cast<uint16_t>(SmsMsgType::GetStatisticsExRes) ? 4 : 0);
                    std::wostringstream oss;
                    oss << L"[STAT] payload_len=" << payload_len
                        << L" req_res=" << GetLe32(payload)
                        << L" type=" << GetLe32(s + 0)
                        << L" fsize=" << GetLe32(s + 4)
                        << L" rf=" << GetLe32(s + 8)
                        << L" demod=" << GetLe32(s + 12)
                        << L" lna=" << GetLe32(s + 16)
                        << L" snr=" << GetLeS32(s + 20)
                        << L" rssi=" << GetLeS32(s + 24)
                        << L" pwr=" << GetLeS32(s + 28)
                        << L" off=" << GetLeS32(s + 32)
                        << L" freq=" << GetLe32(s + 36);
                    if (payload_len >= 272) {
                        oss << L" mrc_snr=" << GetLeS32(s + 256)
                            << L" snr_full=" << GetLe32(s + 260);
                    }
                    Log(oss.str());
                }
                stats_ = parsed;
                locked_ = parsed.demod_locked;
            }
        } else if (frame.type == static_cast<uint16_t>(SmsMsgType::SignalDetectedInd)) {
            locked_ = true;
            stats_.demod_locked = true;
        } else if (frame.type == static_cast<uint16_t>(SmsMsgType::NoSignalInd)) {
            locked_ = false;
            stats_.demod_locked = false;
            stats_.snr_db = 0.0f;
        }
    }
    response_cv_.notify_all();
}

void SianoTuner::OnTransportError(DWORD win32_error) {
    transport_error_.store(win32_error);
    if (ts_ring_) {
        ts_ring_->Close();
    }
    response_cv_.notify_all();
    std::wostringstream oss;
    oss << L"[ERROR] WinUSB bulk IN transport error: Win32 " << win32_error;
    Log(oss.str());
}

bool SianoTuner::SendMessageBytes(const uint8_t* data, size_t length, uint32_t timeout_ms, std::wstring& error_msg) {
    if (verbose_ && length >= kSmsHeaderSize) {
        uint16_t type = GetLe16(data);
        std::wostringstream oss;
        oss << L"[TX] " << Utf8ToWide(SmsMsgTypeName(type))
            << L"(" << type << L") len=" << length;
        Log(oss.str());
    }
    DWORD err = ERROR_SUCCESS;
    if (!transport_.WriteBulk(data, length, timeout_ms, &err)) {
        std::wostringstream oss;
        oss << L"WinUSB bulk OUT failed (Win32 error " << err << L").";
        error_msg = oss.str();
        return false;
    }
    return true;
}

void SianoTuner::ClearResponseCount(SmsMsgType type) {
    std::lock_guard<std::mutex> lock(response_mutex_);
    auto idx = static_cast<size_t>(type);
    if (idx < response_counts_.size()) {
        response_counts_[idx] = 0;
    }
}

bool SianoTuner::WaitResponse(SmsMsgType type, uint32_t timeout_ms, std::wstring& error_msg) {
    auto idx = static_cast<size_t>(type);
    if (idx >= response_counts_.size()) {
        error_msg = L"Invalid Siano response type.";
        return false;
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::unique_lock<std::mutex> lock(response_mutex_);
    bool ok = response_cv_.wait_until(lock, deadline, [&]() {
        return response_counts_[idx] > 0 || transport_error_.load() != ERROR_SUCCESS;
    });

    if (response_counts_[idx] > 0) {
        response_counts_[idx]--;
        return true;
    }

    DWORD err = transport_error_.load();
    std::wostringstream oss;
    if (err != ERROR_SUCCESS) {
        oss << L"Transport error " << err << L" while waiting for "
            << Utf8ToWide(SmsMsgTypeName(static_cast<uint16_t>(type)));
    } else if (!ok) {
        oss << L"Timed out waiting for " << Utf8ToWide(SmsMsgTypeName(static_cast<uint16_t>(type)));
    } else {
        oss << L"Failed waiting for " << Utf8ToWide(SmsMsgTypeName(static_cast<uint16_t>(type)));
    }
    error_msg = oss.str();
    return false;
}

bool SianoTuner::SendAndWait(const uint8_t* data, size_t length, SmsMsgType res_type,
                             uint32_t timeout_ms, std::wstring& error_msg) {
    ClearResponseCount(res_type);
    if (!SendMessageBytes(data, length, kWriteTimeoutMs, error_msg)) {
        return false;
    }
    return WaitResponse(res_type, timeout_ms, error_msg);
}

bool SianoTuner::QueryVersion(std::wstring& error_msg) {
    uint8_t msg[kSmsHeaderSize];
    PackSmsHeader(msg, SmsMsgType::GetVersionExReq, 0, kSmsHifTask, sizeof(msg));
    return SendAndWait(msg, sizeof(msg), SmsMsgType::GetVersionExRes, kControlTimeoutMs, error_msg);
}

bool SianoTuner::LoadFamily2Firmware(const std::wstring& fw_path, int current_mode, std::wstring& error_msg) {
    if (fw_path.empty()) {
        error_msg = L"Firmware file 'isdbt_rio.inp' not found. Place it next to the DLL/EXE or in C:\\Windows\\System32\\drivers\\isdbt_rio.inp.";
        return false;
    }

    std::ifstream file(fw_path, std::ios::binary | std::ios::ate);
    if (!file) {
        error_msg = L"Cannot open firmware file: " + fw_path;
        return false;
    }
    std::streamsize file_size_raw = file.tellg();
    if (file_size_raw < 12) {
        error_msg = L"Firmware file is too small: " + fw_path;
        return false;
    }
    const size_t file_size = static_cast<size_t>(file_size_raw);
    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> file_data(file_size);
    if (!file.read(reinterpret_cast<char*>(file_data.data()), file_size_raw)) {
        error_msg = L"Failed reading firmware file: " + fw_path;
        return false;
    }

    SmsFirmwareHeader fw_hdr{};
    if (!ParseFirmwareHeader(file_data.data(), file_data.size(), fw_hdr)) {
        error_msg = L"Invalid Siano firmware header in: " + fw_path;
        return false;
    }

    // Preserve exact Linux smscore_load_firmware_family2() wire transfer length (full file size,
    // zero-padded for the final 12 bytes beyond fw_hdr.length)
    std::vector<uint8_t> wire_payload(file_size, 0);
    std::memcpy(wire_payload.data(), file_data.data() + 12, fw_hdr.length);
    uint32_t address = fw_hdr.start_address;

    if (current_mode != kDeviceModeNone) {
        uint8_t reload_msg[kSmsHeaderSize];
        PackSmsHeader(reload_msg, SmsMsgType::SwReloadStartReq, 0, kSmsHifTask, sizeof(reload_msg));
        if (!SendAndWait(reload_msg, sizeof(reload_msg), SmsMsgType::SwReloadStartRes, kControlTimeoutMs, error_msg)) {
            return false;
        }
        if (fw_hdr.length < 24) {
            error_msg = L"Firmware payload too short for reload address.";
            return false;
        }
        address = GetLe32(wire_payload.data() + 20);
    }

    // Download firmware in 240-byte chunks
    for (size_t offset = 0; offset < file_size; ) {
        size_t chunk = (std::min)(file_size - offset, kSmsMaxPayloadSize);
        uint8_t dl_msg[kSmsMaxMessageSize];
        const uint16_t msg_len = static_cast<uint16_t>(kSmsHeaderSize + 4 + chunk);
        PackSmsHeader(dl_msg, SmsMsgType::DataDownloadReq, 0, kSmsHifTask, msg_len);
        PutLe32(dl_msg + kSmsHeaderSize, address);
        std::memcpy(dl_msg + kSmsHeaderSize + 4, wire_payload.data() + offset, chunk);
        if (!SendAndWait(dl_msg, msg_len, SmsMsgType::DataDownloadRes, kControlTimeoutMs, error_msg)) {
            return false;
        }
        offset += chunk;
        address += static_cast<uint32_t>(chunk);
    }

    // Validate firmware checksum on device
    {
        uint8_t val_msg[kSmsHeaderSize + 12];
        PackSmsHeader(val_msg, SmsMsgType::DataValidityReq, 0, kSmsHifTask, sizeof(val_msg));
        PutLe32(val_msg + kSmsHeaderSize + 0, fw_hdr.start_address);
        PutLe32(val_msg + kSmsHeaderSize + 4, fw_hdr.length);
        PutLe32(val_msg + kSmsHeaderSize + 8, 0); // regular checksum
        if (!SendAndWait(val_msg, sizeof(val_msg), SmsMsgType::DataValidityRes, kControlTimeoutMs, error_msg)) {
            return false;
        }
    }

    // Trigger firmware execution
    if (current_mode == kDeviceModeNone) {
        uint8_t trig_msg[kSmsHeaderSize + 20];
        PackSmsHeader(trig_msg, SmsMsgType::SwDownloadTriggerReq, 0, kSmsHifTask, sizeof(trig_msg));
        PutLe32(trig_msg + kSmsHeaderSize + 0, fw_hdr.start_address);
        PutLe32(trig_msg + kSmsHeaderSize + 4, 6);
        PutLe32(trig_msg + kSmsHeaderSize + 8, 0x200);
        PutLe32(trig_msg + kSmsHeaderSize + 12, 0);
        PutLe32(trig_msg + kSmsHeaderSize + 16, 4);
        if (!SendAndWait(trig_msg, sizeof(trig_msg), SmsMsgType::SwDownloadTriggerRes, kControlTimeoutMs, error_msg)) {
            return false;
        }
    } else {
        uint8_t exec_msg[kSmsHeaderSize];
        PackSmsHeader(exec_msg, SmsMsgType::SwReloadExecReq, 0, kSmsHifTask, sizeof(exec_msg));
        if (!SendMessageBytes(exec_msg, sizeof(exec_msg), kWriteTimeoutMs, error_msg)) {
            return false;
        }
    }

    // Wait 400ms for firmware to boot
    Sleep(400);
    return true;
}

bool SianoTuner::EnsureIsdbtMode(const std::wstring& fw_path, std::wstring& error_msg) {
    if (!QueryVersion(error_msg)) {
        return false;
    }

    SmsVersionInfo ver{};
    {
        std::lock_guard<std::mutex> lock(response_mutex_);
        ver = version_;
    }

    int mode = ver.current_mode();
    // Do NOT re-send INIT_DEVICE on an already-warm RIO running ISDBT_BDA
    if (mode == kDeviceModeIsdbtBda) {
        return true;
    }

    if ((ver.supported_protocols & (1u << kDeviceModeIsdbtBda)) == 0) {
        if (!LoadFamily2Firmware(fw_path, mode, error_msg)) {
            return false;
        }
        if (!QueryVersion(error_msg)) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(response_mutex_);
            ver = version_;
        }
        if (ver.current_mode() == kDeviceModeIsdbtBda) {
            return true;
        }
    }

    if (ver.rom_version >= 0x0800) {
        uint8_t init_msg[kSmsHeaderSize + 4];
        PackSmsHeader(init_msg, SmsMsgType::InitDeviceReq, 0, kSmsHifTask, sizeof(init_msg));
        PutLe32(init_msg + kSmsHeaderSize, static_cast<uint32_t>(kDeviceModeIsdbtBda));
        if (!SendAndWait(init_msg, sizeof(init_msg), SmsMsgType::InitDeviceRes, kControlTimeoutMs, error_msg)) {
            return false;
        }
    }
    return true;
}

bool SianoTuner::SendPidFilter(uint16_t pid, bool wait_ack, std::wstring& error_msg) {
    uint8_t msg[kSmsHeaderSize + 4];
    PackSmsHeader(msg, SmsMsgType::AddPidFilterReq, kSmsDvbtBdaControlMsgId, kSmsHifTask, sizeof(msg));
    PutLe32(msg + kSmsHeaderSize, static_cast<uint32_t>(pid));
    if (wait_ack) {
        return SendAndWait(msg, sizeof(msg), SmsMsgType::AddPidFilterRes, kControlTimeoutMs, error_msg);
    }
    return SendMessageBytes(msg, sizeof(msg), kWriteTimeoutMs, error_msg);
}

bool SianoTuner::ConfigurePidFilters(const std::vector<uint16_t>& pids, std::wstring& error_msg) {
    if (pids.empty()) {
        // 0x2000 catch-all does not reliably send an ACK on Siano RIO firmware
        return SendPidFilter(kPidCatchAll, false, error_msg);
    }
    for (uint16_t pid : pids) {
        bool need_ack = (pid != kPidCatchAll);
        if (!SendPidFilter(pid, need_ack, error_msg)) {
            return false;
        }
    }
    return true;
}

bool SianoTuner::PerformTuneLocked(uint32_t frequency_hz,
                                   uint32_t lock_timeout_ms,
                                   const std::vector<uint16_t>& pids,
                                   bool& out_locked,
                                   std::wstring& error_msg) {
    out_locked = false;
    if (!transport_.IsOpen()) {
        error_msg = L"Tuner transport is not open.";
        return false;
    }

    // Discard stale TS packets while retuning
    ts_ring_->SetDiscarding(true);
    {
        std::lock_guard<std::mutex> lock(response_mutex_);
        locked_ = false;
        stats_.demod_locked = false;
        stats_.rf_locked = false;
        stats_.snr_db = 0.0f;
    }

    uint8_t tune_msg[kSmsHeaderSize + 16];
    PackSmsHeader(tune_msg, SmsMsgType::IsdbtTuneReq, kSmsDvbtBdaControlMsgId, kSmsHifTask, sizeof(tune_msg));
    PutLe32(tune_msg + kSmsHeaderSize + 0, frequency_hz);
    PutLe32(tune_msg + kSmsHeaderSize + 4, kBwIsdbt13Seg);
    PutLe32(tune_msg + kSmsHeaderSize + 8, 12000000u); // Crystal = 12MHz
    PutLe32(tune_msg + kSmsHeaderSize + 12, 0);        // Segment number = 0

    if (!SendAndWait(tune_msg, sizeof(tune_msg), SmsMsgType::IsdbtTuneRes, kControlTimeoutMs, error_msg)) {
        return false;
    }

    // Wait for demodulator lock up to lock_timeout_ms
    if (lock_timeout_ms > 0) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(lock_timeout_ms);
        uint16_t rom_ver = 0;
        {
            std::lock_guard<std::mutex> lock(response_mutex_);
            rom_ver = version_.rom_version;
        }
        const SmsMsgType stat_req_type = (rom_ver >= 0x0800)
                                             ? SmsMsgType::GetStatisticsExReq
                                             : SmsMsgType::GetStatisticsReq;

        while (transport_error_.load() == ERROR_SUCCESS) {
            {
                std::lock_guard<std::mutex> lock(response_mutex_);
                if (locked_) {
                    out_locked = true;
                    break;
                }
            }

            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                break;
            }

            uint8_t stat_msg[kSmsHeaderSize];
            PackSmsHeader(stat_msg, stat_req_type, kSmsDvbtBdaControlMsgId, kSmsHifTask, sizeof(stat_msg));
            std::wstring ignored_err;
            SendMessageBytes(stat_msg, sizeof(stat_msg), 500, ignored_err);

            auto slice_end = (std::min)(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(100));
            std::unique_lock<std::mutex> lock(response_mutex_);
            response_cv_.wait_until(lock, slice_end, [&]() {
                return locked_ || transport_error_.load() != ERROR_SUCCESS;
            });
            if (locked_) {
                out_locked = true;
                break;
            }
        }
    }

    // Configure PID filter on every tune (for catch-all 0x2000, sends without blocking for ACK)
    if (!ConfigurePidFilters(pids, error_msg)) {
        return false;
    }
    pid_initialized_ = true;

    // Resume accepting TS packets for the new channel
    ts_ring_->SetDiscarding(false);
    return true;
}

bool SianoTuner::ReopenTransportLocked(std::wstring& error_msg) {
    transport_.Close();
    transport_error_.store(ERROR_SUCCESS);
    pid_initialized_ = false;
    {
        std::lock_guard<std::mutex> lock(response_mutex_);
        response_counts_.fill(0);
        locked_ = false;
        stats_.demod_locked = false;
        stats_.snr_db = 0.0f;
    }
    ts_ring_->Reset();
    ts_ring_->SetDiscarding(true);

    // Re-lookup device path in case USB hub briefly reset the port
    std::wstring path = device_info_.device_path;
    auto devices = WinUsbTransport::EnumerateDevices();
    for (const auto& d : devices) {
        if (d.instance_id == device_info_.instance_id && d.is_winusb_bound && d.has_device_path) {
            path = d.device_path;
            device_info_ = d;
            break;
        }
    }

    if (!transport_.Open(path, error_msg)) {
        return false;
    }
    bool reader_ok = transport_.StartAsyncReader(
        [this](const uint8_t* data, size_t len) { OnBulkInData(data, len); },
        [this](DWORD err) { OnTransportError(err); });
    if (!reader_ok) {
        transport_.Close();
        error_msg = L"Failed to restart WinUSB async reader during recovery.";
        return false;
    }
    return EnsureIsdbtMode(loaded_firmware_path_, error_msg);
}

bool SianoTuner::TuneFrequencyHz(uint32_t frequency_hz,
                                 uint32_t lock_timeout_ms,
                                 const std::vector<uint16_t>& pids,
                                 bool& out_locked,
                                 std::wstring& error_msg) {
    out_locked = false;
    if (!IsOpen()) {
        error_msg = L"Tuner is not open.";
        return false;
    }

    std::lock_guard<std::mutex> tlock(tune_mutex_);
    {
        std::lock_guard<std::mutex> hlock(health_mutex_);
        tune_epoch_++;
        tuned_frequency_hz_ = 0; // Pause watchdog until this tune completes
        ever_locked_ = false;
        unlock_tracking_ = false;
        consecutive_recoveries_ = 0;
    }

    bool ok = PerformTuneLocked(frequency_hz, lock_timeout_ms, pids, out_locked, error_msg);
    if (!ok) {
        return false;
    }

    auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> hlock(health_mutex_);
        tuned_frequency_hz_ = frequency_hz;
        tuned_pids_ = pids;
        ever_locked_ = out_locked;
        last_ts_rx_time_ = now;
        unlock_tracking_ = false;
    }
    return true;
}

void SianoTuner::StartWatchdog() {
    StopWatchdog();
    watchdog_stopping_.store(false);
    watchdog_thread_ = std::thread(&SianoTuner::WatchdogThreadMain, this);
}

void SianoTuner::StopWatchdog() {
    watchdog_stopping_.store(true);
    watchdog_cv_.notify_all();
    if (watchdog_thread_.joinable()) {
        watchdog_thread_.join();
    }
}

void SianoTuner::WatchdogThreadMain() {
    const uint32_t poll_ms = (std::max)(250u, watchdog_cfg_.poll_interval_ms);
    const uint32_t stall_ms = (std::max)(1000u, watchdog_cfg_.stall_timeout_ms);

    while (!watchdog_stopping_.load()) {
        {
            std::unique_lock<std::mutex> lk(watchdog_cv_mutex_);
            watchdog_cv_.wait_for(lk, std::chrono::milliseconds(poll_ms), [&]() {
                return watchdog_stopping_.load();
            });
        }
        if (watchdog_stopping_.load() || !open_.load()) {
            break;
        }

        uint64_t epoch = 0;
        uint32_t freq_hz = 0;
        std::vector<uint16_t> pids;
        bool ever_locked = false;
        std::chrono::steady_clock::time_point last_ts{};
        uint32_t consec = 0;
        {
            std::lock_guard<std::mutex> hlock(health_mutex_);
            epoch = tune_epoch_;
            freq_hz = tuned_frequency_hz_;
            pids = tuned_pids_;
            ever_locked = ever_locked_;
            last_ts = last_ts_rx_time_;
            consec = consecutive_recoveries_;
        }

        // Only supervise active channels that have previously locked or delivered TS
        if (freq_hz == 0 || !ever_locked) {
            continue;
        }

        DWORD xfer_err = transport_error_.load();
        if (xfer_err == ERROR_SUCCESS) {
            RequestStatsAsyncThrottled(poll_ms / 2);
        }

        SmsSignalStats st = GetCachedStats();
        auto now = std::chrono::steady_clock::now();
        uint64_t ms_since_ts = 0;
        if (last_ts.time_since_epoch().count() != 0 && now > last_ts) {
            ms_since_ts = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(now - last_ts).count());
        }

        bool unlock_expired = false;
        {
            std::lock_guard<std::mutex> hlock(health_mutex_);
            if (!st.demod_locked) {
                if (!unlock_tracking_) {
                    unlock_tracking_ = true;
                    unlock_since_ = now;
                } else {
                    auto u_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - unlock_since_).count();
                    if (u_ms >= static_cast<long long>(stall_ms)) {
                        unlock_expired = true;
                    }
                }
            } else {
                unlock_tracking_ = false;
            }
        }

        const bool ts_stalled = (ms_since_ts >= stall_ms);
        const bool transport_failed = (xfer_err != ERROR_SUCCESS);
        if (!ts_stalled && !unlock_expired && !transport_failed) {
            continue;
        }

        {
            std::lock_guard<std::mutex> hlock(health_mutex_);
            stall_events_++;
        }

        {
            std::wostringstream oss;
            oss << L"[WATCHDOG] Channel loss detected on " << device_info_.instance_id
                << L" (freq=" << freq_hz << L" Hz, reason="
                << (transport_failed ? L"USB_ERROR" : (ts_stalled ? L"TS_STALL" : L"DEMOD_UNLOCK"))
                << L", since_last_ts=" << ms_since_ts << L"ms, locked=" << (st.demod_locked ? 1 : 0)
                << L", C/N=" << st.snr_db << L"dB)";
            Log(oss.str());
        }

        if (!watchdog_cfg_.auto_recover) {
            // Reset timer so we report periodically rather than every tick without recovering
            std::lock_guard<std::mutex> hlock(health_mutex_);
            last_ts_rx_time_ = now;
            unlock_since_ = now;
            continue;
        }

        if (consec >= watchdog_cfg_.max_consecutive_recoveries) {
            std::wostringstream oss;
            oss << L"[WATCHDOG] Max consecutive recoveries (" << watchdog_cfg_.max_consecutive_recoveries
                << L") reached on " << device_info_.instance_id << L"; pausing recovery until TS resumes or retuned.";
            Log(oss.str());
            std::lock_guard<std::mutex> hlock(health_mutex_);
            last_ts_rx_time_ = now;
            unlock_since_ = now;
            continue;
        }

        std::lock_guard<std::mutex> tlock(tune_mutex_);
        {
            std::lock_guard<std::mutex> hlock(health_mutex_);
            if (tune_epoch_ != epoch || tuned_frequency_hz_ != freq_hz || watchdog_stopping_.load()) {
                continue;
            }
            recovery_attempts_++;
            consecutive_recoveries_++;
        }

        bool locked_after = false;
        std::wstring rec_err;
        bool tuned_ok = false;

        if (!transport_failed) {
            tuned_ok = PerformTuneLocked(freq_hz, 2000, pids, locked_after, rec_err);
        }
        if (!tuned_ok || !locked_after) {
            // Escalate to full WinUSB reopen + firmware verification + retune
            std::wstring reopen_err;
            Log(L"[WATCHDOG] Escalating to WinUSB transport reopen on " + device_info_.instance_id);
            if (ReopenTransportLocked(reopen_err)) {
                tuned_ok = PerformTuneLocked(freq_hz, 2500, pids, locked_after, rec_err);
            } else {
                rec_err = reopen_err;
            }
        }

        auto after_now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> hlock(health_mutex_);
            if (tune_epoch_ == epoch) {
                last_ts_rx_time_ = after_now;
                unlock_tracking_ = false;
                if (tuned_ok && locked_after) {
                    recovery_successes_++;
                    consecutive_recoveries_ = 0;
                }
            }
        }

        std::wostringstream oss;
        if (tuned_ok && locked_after) {
            oss << L"[WATCHDOG] Auto-recovery SUCCEEDED on " << device_info_.instance_id
                << L" (freq=" << freq_hz << L" Hz)";
        } else {
            oss << L"[WATCHDOG] Auto-recovery FAILED on " << device_info_.instance_id
                << L" (freq=" << freq_hz << L" Hz): "
                << (rec_err.empty() ? L"no demod lock" : rec_err);
        }
        Log(oss.str());
    }
}

TunerHealthSnapshot SianoTuner::GetHealthSnapshot() const {
    TunerHealthSnapshot snap;
    snap.open = IsOpen();
    snap.transport_error = transport_error_.load();
    snap.total_ts_bytes = GetTotalTsBytes();
    snap.ts_drops = GetDropCount();

    SmsSignalStats st = GetCachedStats();
    snap.demod_locked = st.demod_locked;
    snap.snr_db = st.snr_db;
    snap.in_band_pwr_dbm = st.in_band_pwr_dbm;
    snap.rssi_dbm = st.rssi_dbm;

    auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> hlock(health_mutex_);
    snap.tuned = (tuned_frequency_hz_ != 0);
    snap.frequency_hz = tuned_frequency_hz_;
    snap.ever_locked = ever_locked_;
    snap.stall_events = stall_events_;
    snap.recovery_attempts = recovery_attempts_;
    snap.recovery_successes = recovery_successes_;
    if (last_ts_rx_time_.time_since_epoch().count() != 0 && now > last_ts_rx_time_) {
        snap.ms_since_last_ts = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_ts_rx_time_).count());
    }
    return snap;
}

void SianoTuner::RequestStatsAsyncThrottled(uint32_t min_interval_ms) {
    if (!IsOpen() || transport_error_.load() != ERROR_SUCCESS) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(stats_req_mutex_);
        auto now = std::chrono::steady_clock::now();
        if (last_stats_req_.time_since_epoch().count() != 0 &&
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_stats_req_).count() < min_interval_ms) {
            return;
        }
        last_stats_req_ = now;
    }

    uint16_t rom_ver = 0;
    {
        std::lock_guard<std::mutex> lock(response_mutex_);
        rom_ver = version_.rom_version;
    }
    const SmsMsgType req_type = (rom_ver >= 0x0800)
                                    ? SmsMsgType::GetStatisticsExReq
                                    : SmsMsgType::GetStatisticsReq;
    uint8_t stat_msg[kSmsHeaderSize];
    PackSmsHeader(stat_msg, req_type, kSmsDvbtBdaControlMsgId, kSmsHifTask, sizeof(stat_msg));
    std::wstring ignored_err;
    SendMessageBytes(stat_msg, sizeof(stat_msg), 250, ignored_err);
}

bool SianoTuner::QueryStatsSync(uint32_t timeout_ms, SmsSignalStats& out_stats) {
    if (!IsOpen()) {
        return false;
    }
    uint16_t rom_ver = 0;
    {
        std::lock_guard<std::mutex> lock(response_mutex_);
        rom_ver = version_.rom_version;
    }
    const SmsMsgType req_type = (rom_ver >= 0x0800)
                                    ? SmsMsgType::GetStatisticsExReq
                                    : SmsMsgType::GetStatisticsReq;
    const SmsMsgType res_type = (rom_ver >= 0x0800)
                                    ? SmsMsgType::GetStatisticsExRes
                                    : SmsMsgType::GetStatisticsRes;
    uint8_t stat_msg[kSmsHeaderSize];
    PackSmsHeader(stat_msg, req_type, kSmsDvbtBdaControlMsgId, kSmsHifTask, sizeof(stat_msg));
    std::wstring ignored_err;
    if (!SendAndWait(stat_msg, sizeof(stat_msg), res_type, timeout_ms, ignored_err)) {
        return false;
    }
    out_stats = GetCachedStats();
    return out_stats.valid;
}

SmsSignalStats SianoTuner::GetCachedStats() const {
    std::lock_guard<std::mutex> lock(response_mutex_);
    return stats_;
}

float SianoTuner::GetSignalLevelDb() {
    RequestStatsAsyncThrottled(400);
    std::lock_guard<std::mutex> lock(response_mutex_);
    return stats_.demod_locked ? stats_.snr_db : 0.0f;
}

DWORD SianoTuner::WaitTsStream(DWORD timeout_ms) {
    if (!ts_ring_) {
        return WAIT_FAILED;
    }
    return ts_ring_->WaitForData(timeout_ms);
}

size_t SianoTuner::GetReadyChunkCount() const {
    return ts_ring_ ? ts_ring_->ReadyCount() : 0;
}

bool SianoTuner::PopTsChunk(std::vector<uint8_t>& out, size_t* remaining_chunks) {
    if (!ts_ring_) {
        return false;
    }
    return ts_ring_->Pop(out, remaining_chunks);
}

bool SianoTuner::PopTsChunkInto(uint8_t* dst, size_t dst_capacity, size_t& out_size, size_t* remaining_chunks) {
    if (!ts_ring_) {
        return false;
    }
    return ts_ring_->PopInto(dst, dst_capacity, out_size, remaining_chunks);
}

void SianoTuner::PurgeTsStream() {
    if (ts_ring_) {
        ts_ring_->Purge();
    }
}

uint64_t SianoTuner::GetDropCount() const {
    return ts_ring_ ? ts_ring_->DropCount() : 0;
}

uint64_t SianoTuner::GetTotalTsBytes() const {
    return ts_ring_ ? ts_ring_->TotalBytes() : 0;
}

} // namespace px_s1ud
