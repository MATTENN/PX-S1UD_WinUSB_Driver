#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winusb.h>

namespace px_s1ud {

// Custom Device Interface GUID used by px_s1ud_winusb.inf:
// {9C7A3B21-6E4F-4D82-A5B1-3F8E7C1D2080}
inline constexpr GUID kPxS1udWinUsbInterfaceGuid = {
    0x9c7a3b21, 0x6e4f, 0x4d82,
    {0xa5, 0xb1, 0x3f, 0x8e, 0x7c, 0x1d, 0x20, 0x80}
};

struct UsbDeviceInfo {
    uint16_t vendor_id = 0;
    uint16_t product_id = 0;
    std::wstring model_name;
    std::wstring friendly_name;
    std::wstring instance_id;
    std::wstring location_info;
    std::wstring service_name;
    std::wstring device_path;
    bool is_winusb_bound = false;
    bool has_device_path = false;
};

using BulkInCallback = std::function<void(const uint8_t* data, size_t length)>;
using TransportErrorCallback = std::function<void(DWORD win32_error)>;

class WinUsbTransport {
public:
    static constexpr size_t kNumReadTransfers = 32;
    static constexpr size_t kReadTransferSize = 16384; // 16 KiB (multiple of 512)

    WinUsbTransport();
    ~WinUsbTransport();

    WinUsbTransport(const WinUsbTransport&) = delete;
    WinUsbTransport& operator=(const WinUsbTransport&) = delete;

    // Enumerate all present Siano RIO USB devices (including ones not yet bound to WinUSB).
    static std::vector<UsbDeviceInfo> EnumerateDevices();

    bool Open(const std::wstring& device_path, std::wstring& error_msg);
    void Close();
    bool IsOpen() const { return winusb_handle_ != nullptr; }

    bool StartAsyncReader(BulkInCallback on_data, TransportErrorCallback on_error);
    void StopAsyncReader();

    bool WriteBulk(const uint8_t* data, size_t length, uint32_t timeout_ms, DWORD* out_win32_error = nullptr);

    uint8_t in_pipe_id() const { return in_pipe_id_; }
    uint8_t out_pipe_id() const { return out_pipe_id_; }
    uint16_t max_packet_size() const { return max_packet_size_; }
    size_t response_alignment() const { return response_alignment_; }

private:
    struct ReadSlot {
        std::vector<uint8_t> buffer;
        OVERLAPPED ov{};
        HANDLE event = nullptr;
        bool pending = false;
    };

    void ReaderThreadMain();
    bool SubmitReadSlot(ReadSlot& slot, DWORD& err_out);

    HANDLE file_handle_ = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE winusb_handle_ = nullptr;
    uint8_t in_pipe_id_ = 0;
    uint8_t out_pipe_id_ = 0;
    uint16_t max_packet_size_ = 512;
    size_t response_alignment_ = 504;

    std::mutex write_mutex_;
    HANDLE write_event_ = nullptr;

    std::atomic<bool> reader_stopping_{false};
    HANDLE stop_event_ = nullptr;
    std::thread reader_thread_;
    std::vector<ReadSlot> read_slots_;
    BulkInCallback on_data_;
    TransportErrorCallback on_error_;
};

} // namespace px_s1ud
