#pragma once

#include "siano_protocol.h"
#include "winusb_transport.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace px_s1ud {

// Thread-safe TS chunk ring buffer with Windows event notification for BonDriver WaitTsStream().
class TsRingBuffer {
public:
    explicit TsRingBuffer(size_t max_chunks = 512, size_t max_chunk_bytes = 16384);
    ~TsRingBuffer();

    TsRingBuffer(const TsRingBuffer&) = delete;
    TsRingBuffer& operator=(const TsRingBuffer&) = delete;

    void Push(const uint8_t* data, size_t length);
    bool Pop(std::vector<uint8_t>& out, size_t* remaining_chunks = nullptr);
    bool PopInto(uint8_t* dst, size_t dst_capacity, size_t& out_size, size_t* remaining_chunks = nullptr);

    void Purge();
    void SetDiscarding(bool discarding);
    void Close();
    void Reset();

    // Wait until data is available, closed, or timeout expires.
    // Returns WAIT_OBJECT_0 (data ready), WAIT_TIMEOUT, or WAIT_ABANDONED (closed).
    DWORD WaitForData(DWORD timeout_ms);

    size_t ReadyCount() const;
    uint64_t DropCount() const;
    uint64_t TotalBytes() const;

private:
    struct Slot {
        std::vector<uint8_t> data;
        size_t length = 0;
    };

    mutable std::mutex mutex_;
    std::vector<Slot> slots_;
    size_t max_chunk_bytes_ = 16384;
    size_t head_ = 0;
    size_t tail_ = 0;
    size_t count_ = 0;
    uint64_t drops_ = 0;
    uint64_t total_bytes_ = 0;
    bool discarding_ = false;
    bool closed_ = false;
    HANDLE data_event_ = nullptr;
    HANDLE close_event_ = nullptr;
};

struct WatchdogConfig {
    bool enabled = true;
    bool auto_recover = true;
    uint32_t stall_timeout_ms = 3000;
    uint32_t poll_interval_ms = 1000;
    uint32_t max_consecutive_recoveries = 5;
};

struct TunerHealthSnapshot {
    bool open = false;
    bool tuned = false;
    bool ever_locked = false;
    bool demod_locked = false;
    uint32_t frequency_hz = 0;
    float snr_db = 0.0f;
    int32_t in_band_pwr_dbm = 0;
    int32_t rssi_dbm = 0;
    uint64_t total_ts_bytes = 0;
    uint64_t ts_drops = 0;
    uint64_t stall_events = 0;
    uint64_t recovery_attempts = 0;
    uint64_t recovery_successes = 0;
    uint32_t ms_since_last_ts = 0;
    DWORD transport_error = ERROR_SUCCESS;
};

struct TunerOpenOptions {
    int device_index = -1;            // -1 = first available WinUSB device; >= 0 = specific index
    std::wstring instance_id_filter;  // Optional substring match against USB instance ID
    std::wstring firmware_path;       // Explicit firmware path (empty = auto-search)
    std::wstring module_dir;          // Directory of DLL/EXE for relative firmware lookup
    size_t ts_queue_slots = 512;      // Number of 16KB TS queue slots (~8MB)
    WatchdogConfig watchdog;
    bool verbose = false;
    std::function<void(const std::wstring&)> log_callback;
};

class SianoTuner {
public:
    SianoTuner();
    ~SianoTuner();

    SianoTuner(const SianoTuner&) = delete;
    SianoTuner& operator=(const SianoTuner&) = delete;

    static std::vector<UsbDeviceInfo> EnumerateDevices();
    static std::wstring ResolveFirmwarePath(const std::wstring& explicit_path,
                                            const std::wstring& module_dir);

    bool Open(const TunerOpenOptions& options, std::wstring& error_msg);
    void Close();
    bool IsOpen() const;

    // Tune to frequency (Hz). Sets out_locked if demodulator locked within lock_timeout_ms.
    // Returns true if the tune command itself succeeded (even if no signal locked within timeout).
    bool TuneFrequencyHz(uint32_t frequency_hz,
                         uint32_t lock_timeout_ms,
                         const std::vector<uint16_t>& pids,
                         bool& out_locked,
                         std::wstring& error_msg);

    bool ConfigurePidFilters(const std::vector<uint16_t>& pids, std::wstring& error_msg);

    // Non-blocking stats access (throttled background refresh)
    void RequestStatsAsyncThrottled(uint32_t min_interval_ms = 250);
    bool QueryStatsSync(uint32_t timeout_ms, SmsSignalStats& out_stats);
    SmsSignalStats GetCachedStats() const;
    float GetSignalLevelDb();

    // TS Stream access
    DWORD WaitTsStream(DWORD timeout_ms);
    size_t GetReadyChunkCount() const;
    bool PopTsChunk(std::vector<uint8_t>& out, size_t* remaining_chunks = nullptr);
    bool PopTsChunkInto(uint8_t* dst, size_t dst_capacity, size_t& out_size, size_t* remaining_chunks = nullptr);
    void PurgeTsStream();

    uint64_t GetDropCount() const;
    uint64_t GetTotalTsBytes() const;
    TunerHealthSnapshot GetHealthSnapshot() const;
    DWORD GetTransportError() const { return transport_error_.load(); }
    const UsbDeviceInfo& DeviceInfo() const { return device_info_; }
    const SmsVersionInfo& VersionInfo() const { return version_; }
    const std::wstring& LoadedFirmwarePath() const { return loaded_firmware_path_; }

private:
    void Log(const std::wstring& msg) const;
    void OnBulkInData(const uint8_t* data, size_t length);
    void OnTransportError(DWORD win32_error);
    void StartWatchdog();
    void StopWatchdog();
    void WatchdogThreadMain();
    bool PerformTuneLocked(uint32_t frequency_hz,
                           uint32_t lock_timeout_ms,
                           const std::vector<uint16_t>& pids,
                           bool& out_locked,
                           std::wstring& error_msg);
    bool ReopenTransportLocked(std::wstring& error_msg);

    bool SendMessageBytes(const uint8_t* data, size_t length, uint32_t timeout_ms, std::wstring& error_msg);
    void ClearResponseCount(SmsMsgType type);
    bool WaitResponse(SmsMsgType type, uint32_t timeout_ms, std::wstring& error_msg);
    bool SendAndWait(const uint8_t* data, size_t length, SmsMsgType res_type,
                     uint32_t timeout_ms, std::wstring& error_msg);

    bool QueryVersion(std::wstring& error_msg);
    bool LoadFamily2Firmware(const std::wstring& fw_path, int current_mode, std::wstring& error_msg);
    bool EnsureIsdbtMode(const std::wstring& fw_path, std::wstring& error_msg);
    bool SendPidFilter(uint16_t pid, bool wait_ack, std::wstring& error_msg);

    WinUsbTransport transport_;
    std::unique_ptr<TsRingBuffer> ts_ring_;

    UsbDeviceInfo device_info_;
    std::wstring loaded_firmware_path_;
    bool verbose_ = false;
    std::function<void(const std::wstring&)> log_callback_;

    mutable std::mutex response_mutex_;
    std::condition_variable response_cv_;
    std::array<uint32_t, 1024> response_counts_{};
    SmsVersionInfo version_{};
    SmsSignalStats stats_{};
    bool locked_ = false;

    std::atomic<DWORD> transport_error_{ERROR_SUCCESS};
    std::atomic<bool> open_{false};
    bool pid_initialized_ = false;

    std::mutex stats_req_mutex_;
    std::chrono::steady_clock::time_point last_stats_req_{};

    // Watchdog & channel-loss recovery state
    WatchdogConfig watchdog_cfg_;
    std::mutex tune_mutex_;
    mutable std::mutex health_mutex_;
    uint64_t tune_epoch_ = 0;
    uint32_t tuned_frequency_hz_ = 0;
    std::vector<uint16_t> tuned_pids_;
    bool ever_locked_ = false;
    std::chrono::steady_clock::time_point last_ts_rx_time_{};
    std::chrono::steady_clock::time_point unlock_since_{};
    bool unlock_tracking_ = false;
    uint64_t stall_events_ = 0;
    uint64_t recovery_attempts_ = 0;
    uint64_t recovery_successes_ = 0;
    uint32_t consecutive_recoveries_ = 0;

    std::atomic<bool> watchdog_stopping_{false};
    std::mutex watchdog_cv_mutex_;
    std::condition_variable watchdog_cv_;
    std::thread watchdog_thread_;
};

} // namespace px_s1ud
