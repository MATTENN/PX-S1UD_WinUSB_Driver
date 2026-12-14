#pragma once

#include "IBonDriver2.h"
#include "../core/siano_tuner.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

class CBonDriverPxS1ud final : public IBonDriver2 {
public:
    explicit CBonDriverPxS1ud(HMODULE module_handle);
    ~CBonDriverPxS1ud();

    // IBonDriver
    const BOOL OpenTuner(void) override;
    void CloseTuner(void) override;

    const BOOL SetChannel(const BYTE bCh) override;
    const float GetSignalLevel(void) override;

    const DWORD WaitTsStream(const DWORD dwTimeOut = 0) override;
    const DWORD GetReadyCount(void) override;

    const BOOL GetTsStream(BYTE* pDst, DWORD* pdwSize, DWORD* pdwRemain) override;
    const BOOL GetTsStream(BYTE** ppDst, DWORD* pdwSize, DWORD* pdwRemain) override;

    void PurgeTsStream(void) override;

    // IBonDriver2
    LPCTSTR GetTunerName(void) override;
    const BOOL IsTunerOpening(void) override;

    LPCTSTR EnumTuningSpace(const DWORD dwSpace) override;
    LPCTSTR EnumChannelName(const DWORD dwSpace, const DWORD dwChannel) override;

    const BOOL SetChannel(const DWORD dwSpace, const DWORD dwChannel) override;

    const DWORD GetCurSpace(void) override;
    const DWORD GetCurChannel(void) override;

    void Release(void) override;

private:
    struct ChannelEntry {
        std::wstring name;
        uint32_t frequency_hz = 0;
    };

    struct TuningSpace {
        std::wstring name;
        std::vector<ChannelEntry> channels;
    };

    struct Config {
        int device_index = -1;
        std::wstring device_instance_filter;
        std::wstring firmware_path;
        uint32_t lock_timeout_ms = 2000;
        size_t ts_queue_slots = 512;
        bool enable_catv_space = true;
        bool watchdog_enabled = true;
        bool auto_recover = true;
        uint32_t stall_timeout_ms = 3000;
        std::wstring log_file;
        bool debug_log = false;
    };

    void LoadConfig();
    void BuildChannelTable();
    void WriteLog(const std::wstring& msg) const;

    HMODULE module_handle_ = nullptr;
    std::wstring module_dir_;
    std::wstring ini_path_;
    std::wstring resolved_log_path_;
    std::wstring tuner_name_;
    Config config_;
    std::vector<TuningSpace> spaces_;

    mutable std::mutex api_mutex_;
    mutable std::mutex stream_mutex_;
    mutable std::mutex log_mutex_;
    px_s1ud::SianoTuner tuner_;
    DWORD cur_space_ = 0xFFFFFFFFu;
    DWORD cur_channel_ = 0xFFFFFFFFu;
    std::vector<uint8_t> last_ts_chunk_;
};
