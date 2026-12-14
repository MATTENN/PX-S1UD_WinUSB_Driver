#include "winusb_transport.h"
#include "siano_protocol.h"

#include <algorithm>
#include <cwctype>
#include <sstream>

#include <initguid.h>
#include <objbase.h>
#include <setupapi.h>
#include <usbiodef.h>
#include <cfgmgr32.h>

namespace px_s1ud {

namespace {

std::wstring ToUpper(std::wstring s) {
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

bool ParseHex4(const std::wstring& s, size_t pos, uint16_t& out) {
    if (pos + 4 > s.size()) {
        return false;
    }
    uint16_t val = 0;
    for (size_t i = 0; i < 4; ++i) {
        wchar_t c = s[pos + i];
        uint16_t d = 0;
        if (c >= L'0' && c <= L'9') {
            d = static_cast<uint16_t>(c - L'0');
        } else if (c >= L'A' && c <= L'F') {
            d = static_cast<uint16_t>(10 + (c - L'A'));
        } else if (c >= L'a' && c <= L'f') {
            d = static_cast<uint16_t>(10 + (c - L'a'));
        } else {
            return false;
        }
        val = static_cast<uint16_t>((val << 4) | d);
    }
    out = val;
    return true;
}

bool ExtractVidPid(const std::wstring& instance_id, uint16_t& vid, uint16_t& pid) {
    std::wstring upper = ToUpper(instance_id);
    size_t vpos = upper.find(L"VID_");
    size_t ppos = upper.find(L"PID_");
    if (vpos == std::wstring::npos || ppos == std::wstring::npos) {
        return false;
    }
    return ParseHex4(upper, vpos + 4, vid) && ParseHex4(upper, ppos + 4, pid);
}

std::wstring GetDevRegistryString(HDEVINFO dev_info, SP_DEVINFO_DATA* dev_data, DWORD prop) {
    DWORD reg_type = 0;
    DWORD required = 0;
    SetupDiGetDeviceRegistryPropertyW(dev_info, dev_data, prop, &reg_type, nullptr, 0, &required);
    if (required == 0) {
        return {};
    }
    std::vector<BYTE> buf(required);
    if (!SetupDiGetDeviceRegistryPropertyW(dev_info, dev_data, prop, &reg_type, buf.data(), required, nullptr)) {
        return {};
    }
    if (reg_type == REG_SZ || reg_type == REG_EXPAND_SZ || reg_type == REG_MULTI_SZ) {
        const wchar_t* ws = reinterpret_cast<const wchar_t*>(buf.data());
        size_t max_chars = required / sizeof(wchar_t);
        size_t len = wcsnlen(ws, max_chars);
        return std::wstring(ws, len);
    }
    return {};
}

std::vector<GUID> ReadDeviceInterfaceGuidsFromRegistry(HDEVINFO dev_info, SP_DEVINFO_DATA* dev_data) {
    std::vector<GUID> result;
    HKEY hkey = SetupDiOpenDevRegKey(dev_info, dev_data, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
    if (hkey == INVALID_HANDLE_VALUE) {
        return result;
    }

    auto read_value = [&](const wchar_t* value_name) {
        DWORD type = 0;
        DWORD size = 0;
        if (RegQueryValueExW(hkey, value_name, nullptr, &type, nullptr, &size) != ERROR_SUCCESS || size == 0) {
            return;
        }
        std::vector<BYTE> buf(size + sizeof(wchar_t) * 2, 0);
        if (RegQueryValueExW(hkey, value_name, nullptr, &type, buf.data(), &size) != ERROR_SUCCESS) {
            return;
        }
        if (type == REG_MULTI_SZ) {
            const wchar_t* p = reinterpret_cast<const wchar_t*>(buf.data());
            while (*p) {
                GUID g{};
                if (SUCCEEDED(CLSIDFromString(p, &g))) {
                    result.push_back(g);
                }
                p += wcslen(p) + 1;
            }
        } else if (type == REG_SZ) {
            const wchar_t* p = reinterpret_cast<const wchar_t*>(buf.data());
            GUID g{};
            if (SUCCEEDED(CLSIDFromString(p, &g))) {
                result.push_back(g);
            }
        }
    };

    read_value(L"DeviceInterfaceGUIDs");
    read_value(L"DeviceInterfaceGUID");
    RegCloseKey(hkey);
    return result;
}

std::wstring FindDeviceInterfacePath(const GUID& guid, const std::wstring& instance_id) {
    HDEVINFO if_set = SetupDiGetClassDevsW(
        &guid, instance_id.c_str(), nullptr,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (if_set == INVALID_HANDLE_VALUE) {
        return {};
    }

    std::wstring path;
    SP_DEVICE_INTERFACE_DATA if_data{};
    if_data.cbSize = sizeof(if_data);
    if (SetupDiEnumDeviceInterfaces(if_set, nullptr, &guid, 0, &if_data)) {
        DWORD required = 0;
        SetupDiGetDeviceInterfaceDetailW(if_set, &if_data, nullptr, 0, &required, nullptr);
        if (required > 0) {
            std::vector<BYTE> detail_buf(required);
            auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detail_buf.data());
            detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
            if (SetupDiGetDeviceInterfaceDetailW(if_set, &if_data, detail, required, nullptr, nullptr)) {
                path = detail->DevicePath;
            }
        }
    }

    SetupDiDestroyDeviceInfoList(if_set);
    return path;
}

std::wstring FormatWin32Error(const wchar_t* prefix, DWORD err) {
    std::wostringstream oss;
    oss << prefix << L" (Win32 error " << err << L")";
    wchar_t* msg = nullptr;
    DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    if (FormatMessageW(flags, nullptr, err, 0, reinterpret_cast<LPWSTR>(&msg), 0, nullptr) && msg) {
        std::wstring text(msg);
        while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n')) {
            text.pop_back();
        }
        oss << L": " << text;
        LocalFree(msg);
    }
    return oss.str();
}

} // namespace

WinUsbTransport::WinUsbTransport() = default;

WinUsbTransport::~WinUsbTransport() {
    Close();
}

std::vector<UsbDeviceInfo> WinUsbTransport::EnumerateDevices() {
    std::vector<UsbDeviceInfo> devices;

    HDEVINFO dev_info = SetupDiGetClassDevsW(
        nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (dev_info == INVALID_HANDLE_VALUE) {
        return devices;
    }

    SP_DEVINFO_DATA dev_data{};
    dev_data.cbSize = sizeof(dev_data);
    for (DWORD index = 0; SetupDiEnumDeviceInfo(dev_info, index, &dev_data); ++index) {
        wchar_t inst_buf[MAX_DEVICE_ID_LEN] = {};
        if (CM_Get_Device_IDW(dev_data.DevInst, inst_buf, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) {
            continue;
        }
        std::wstring instance_id(inst_buf);

        uint16_t vid = 0, pid = 0;
        if (!ExtractVidPid(instance_id, vid, pid)) {
            continue;
        }
        if (!IsSupportedRioDevice(vid, pid)) {
            continue;
        }

        UsbDeviceInfo info;
        info.vendor_id = vid;
        info.product_id = pid;
        info.model_name = Utf8ToWide(SupportedDeviceModelName(vid, pid));
        info.instance_id = instance_id;
        info.friendly_name = GetDevRegistryString(dev_info, &dev_data, SPDRP_FRIENDLYNAME);
        if (info.friendly_name.empty()) {
            info.friendly_name = GetDevRegistryString(dev_info, &dev_data, SPDRP_DEVICEDESC);
        }
        info.location_info = GetDevRegistryString(dev_info, &dev_data, SPDRP_LOCATION_INFORMATION);
        info.service_name = GetDevRegistryString(dev_info, &dev_data, SPDRP_SERVICE);
        info.is_winusb_bound = (ToUpper(info.service_name) == L"WINUSB");

        // Discover WinUSB interface path:
        // 1. Any DeviceInterfaceGUIDs registered in device parameters (works for Zadig & custom INF)
        // 2. Our custom kPxS1udWinUsbInterfaceGuid
        // 3. Standard GUID_DEVINTERFACE_USB_DEVICE
        std::vector<GUID> candidate_guids = ReadDeviceInterfaceGuidsFromRegistry(dev_info, &dev_data);
        candidate_guids.push_back(kPxS1udWinUsbInterfaceGuid);
        candidate_guids.push_back(GUID_DEVINTERFACE_USB_DEVICE);

        for (const auto& g : candidate_guids) {
            std::wstring path = FindDeviceInterfacePath(g, instance_id);
            if (!path.empty()) {
                info.device_path = std::move(path);
                info.has_device_path = true;
                break;
            }
        }

        devices.push_back(std::move(info));
    }

    SetupDiDestroyDeviceInfoList(dev_info);

    // Deterministic ordering by instance ID so DeviceIndex stays stable across boots
    std::sort(devices.begin(), devices.end(),
              [](const UsbDeviceInfo& a, const UsbDeviceInfo& b) {
                  return a.instance_id < b.instance_id;
              });
    return devices;
}

bool WinUsbTransport::Open(const std::wstring& device_path, std::wstring& error_msg) {
    Close();

    if (device_path.empty()) {
        error_msg = L"Empty WinUSB device path.";
        return false;
    }

    // Exclusive open (share mode 0) prevents two processes from corrupting the same USB tuner
    file_handle_ = CreateFileW(
        device_path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
        nullptr);

    if (file_handle_ == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        error_msg = FormatWin32Error(L"CreateFileW failed on WinUSB device", err);
        return false;
    }

    if (!WinUsb_Initialize(file_handle_, &winusb_handle_)) {
        DWORD err = GetLastError();
        CloseHandle(file_handle_);
        file_handle_ = INVALID_HANDLE_VALUE;
        error_msg = FormatWin32Error(L"WinUsb_Initialize failed", err);
        return false;
    }

    USB_INTERFACE_DESCRIPTOR iface_desc{};
    if (!WinUsb_QueryInterfaceSettings(winusb_handle_, 0, &iface_desc)) {
        DWORD err = GetLastError();
        Close();
        error_msg = FormatWin32Error(L"WinUsb_QueryInterfaceSettings failed", err);
        return false;
    }

    in_pipe_id_ = 0;
    out_pipe_id_ = 0;
    max_packet_size_ = 512;

    for (UCHAR i = 0; i < iface_desc.bNumEndpoints; ++i) {
        WINUSB_PIPE_INFORMATION pipe_info{};
        if (!WinUsb_QueryPipe(winusb_handle_, 0, i, &pipe_info)) {
            continue;
        }
        if (pipe_info.PipeType != UsbdPipeTypeBulk) {
            continue;
        }
        if (USB_ENDPOINT_DIRECTION_IN(pipe_info.PipeId)) {
            if (in_pipe_id_ == 0) {
                in_pipe_id_ = pipe_info.PipeId;
                max_packet_size_ = pipe_info.MaximumPacketSize;
            }
        } else {
            if (out_pipe_id_ == 0 || pipe_info.PipeId == 0x02) {
                out_pipe_id_ = pipe_info.PipeId;
            }
        }
    }

    if (in_pipe_id_ == 0) {
        Close();
        error_msg = L"Bulk IN endpoint not found on USB interface.";
        return false;
    }
    if (out_pipe_id_ == 0) {
        // Siano RIO uses fixed bulk OUT endpoint 0x02
        out_pipe_id_ = 0x02;
    }

    response_alignment_ = (max_packet_size_ > kSmsHeaderSize)
                              ? (static_cast<size_t>(max_packet_size_) - kSmsHeaderSize)
                              : 0;

    // Configure WinUSB pipe policies for reliable high-throughput streaming
    UCHAR raw_io = 1;
    WinUsb_SetPipePolicy(winusb_handle_, in_pipe_id_, RAW_IO, sizeof(raw_io), &raw_io);

    UCHAR auto_clear = 1;
    WinUsb_SetPipePolicy(winusb_handle_, in_pipe_id_, AUTO_CLEAR_STALL, sizeof(auto_clear), &auto_clear);
    WinUsb_SetPipePolicy(winusb_handle_, out_pipe_id_, AUTO_CLEAR_STALL, sizeof(auto_clear), &auto_clear);

    ULONG out_timeout = 1000;
    WinUsb_SetPipePolicy(winusb_handle_, out_pipe_id_, PIPE_TRANSFER_TIMEOUT, sizeof(out_timeout), &out_timeout);

    // Flush stale IN data without blindly sending CLEAR_FEATURE(HALT) to OUT on warm devices
    WinUsb_FlushPipe(winusb_handle_, in_pipe_id_);

    write_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!write_event_ || !stop_event_) {
        DWORD err = GetLastError();
        Close();
        error_msg = FormatWin32Error(L"CreateEventW failed", err);
        return false;
    }

    return true;
}

void WinUsbTransport::Close() {
    StopAsyncReader();

    if (write_event_) {
        CloseHandle(write_event_);
        write_event_ = nullptr;
    }
    if (stop_event_) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
    if (winusb_handle_) {
        WinUsb_Free(winusb_handle_);
        winusb_handle_ = nullptr;
    }
    if (file_handle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(file_handle_);
        file_handle_ = INVALID_HANDLE_VALUE;
    }
    in_pipe_id_ = 0;
    out_pipe_id_ = 0;
}

bool WinUsbTransport::SubmitReadSlot(ReadSlot& slot, DWORD& err_out) {
    ResetEvent(slot.event);
    std::memset(&slot.ov, 0, sizeof(slot.ov));
    slot.ov.hEvent = slot.event;
    slot.pending = false;

    ULONG transferred = 0;
    BOOL ok = WinUsb_ReadPipe(
        winusb_handle_,
        in_pipe_id_,
        slot.buffer.data(),
        static_cast<ULONG>(slot.buffer.size()),
        &transferred,
        &slot.ov);

    if (ok) {
        slot.pending = true;
        err_out = ERROR_SUCCESS;
        return true;
    }

    DWORD err = GetLastError();
    if (err == ERROR_IO_PENDING) {
        slot.pending = true;
        err_out = ERROR_SUCCESS;
        return true;
    }

    err_out = err;
    return false;
}

bool WinUsbTransport::StartAsyncReader(BulkInCallback on_data, TransportErrorCallback on_error) {
    if (!winusb_handle_) {
        return false;
    }
    StopAsyncReader();

    on_data_ = std::move(on_data);
    on_error_ = std::move(on_error);
    reader_stopping_.store(false);
    ResetEvent(stop_event_);

    read_slots_.clear();
    read_slots_.resize(kNumReadTransfers);
    for (auto& slot : read_slots_) {
        slot.buffer.resize(kReadTransferSize);
        slot.event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!slot.event) {
            StopAsyncReader();
            return false;
        }
    }

    // Prime the entire async bulk IN ring before spawning the reader thread
    for (auto& slot : read_slots_) {
        DWORD err = 0;
        if (!SubmitReadSlot(slot, err)) {
            WinUsb_AbortPipe(winusb_handle_, in_pipe_id_);
            StopAsyncReader();
            return false;
        }
    }

    reader_thread_ = std::thread(&WinUsbTransport::ReaderThreadMain, this);
    // Elevate USB reader thread priority to minimize TS packet drop under load
    SetThreadPriority(reader_thread_.native_handle(), THREAD_PRIORITY_ABOVE_NORMAL);
    return true;
}

void WinUsbTransport::StopAsyncReader() {
    reader_stopping_.store(true);
    if (stop_event_) {
        SetEvent(stop_event_);
    }
    if (winusb_handle_ && in_pipe_id_ != 0) {
        WinUsb_AbortPipe(winusb_handle_, in_pipe_id_);
    }
    if (reader_thread_.joinable()) {
        reader_thread_.join();
    }
    for (auto& slot : read_slots_) {
        if (slot.pending && winusb_handle_) {
            ULONG dummy = 0;
            WinUsb_GetOverlappedResult(winusb_handle_, &slot.ov, &dummy, TRUE);
            slot.pending = false;
        }
        if (slot.event) {
            CloseHandle(slot.event);
            slot.event = nullptr;
        }
    }
    read_slots_.clear();
    on_data_ = nullptr;
    on_error_ = nullptr;
}

void WinUsbTransport::ReaderThreadMain() {
    size_t next_slot = 0;
    while (!reader_stopping_.load()) {
        ReadSlot& slot = read_slots_[next_slot];
        if (!slot.pending) {
            DWORD err = 0;
            if (!SubmitReadSlot(slot, err)) {
                if (!reader_stopping_.load() && on_error_) {
                    on_error_(err);
                }
                break;
            }
        }

        HANDLE handles[2] = { stop_event_, slot.event };
        DWORD wait_rc = WaitForMultipleObjects(2, handles, FALSE, 250);
        if (wait_rc == WAIT_OBJECT_0) {
            break;
        }
        if (wait_rc == WAIT_TIMEOUT) {
            continue;
        }
        if (wait_rc != WAIT_OBJECT_0 + 1) {
            DWORD err = GetLastError();
            if (!reader_stopping_.load() && on_error_) {
                on_error_(err);
            }
            break;
        }

        ULONG transferred = 0;
        BOOL ok = WinUsb_GetOverlappedResult(winusb_handle_, &slot.ov, &transferred, FALSE);
        slot.pending = false;

        if (!ok) {
            DWORD err = GetLastError();
            if (reader_stopping_.load() || err == ERROR_OPERATION_ABORTED) {
                break;
            }
            // Fatal USB disconnect / I/O failure
            if (on_error_) {
                on_error_(err);
            }
            break;
        }

        if (transferred > 0 && on_data_) {
            on_data_(slot.buffer.data(), static_cast<size_t>(transferred));
        }

        // Immediately resubmit this slot to the tail of the USB bulk IN queue
        if (!reader_stopping_.load()) {
            DWORD err = 0;
            if (!SubmitReadSlot(slot, err)) {
                if (!reader_stopping_.load() && on_error_) {
                    on_error_(err);
                }
                break;
            }
        }

        next_slot = (next_slot + 1) % read_slots_.size();
    }
}

bool WinUsbTransport::WriteBulk(const uint8_t* data, size_t length, uint32_t timeout_ms, DWORD* out_win32_error) {
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (!winusb_handle_ || !write_event_ || !data || length == 0) {
        if (out_win32_error) *out_win32_error = ERROR_INVALID_HANDLE;
        return false;
    }

    ResetEvent(write_event_);
    OVERLAPPED ov{};
    ov.hEvent = write_event_;

    ULONG written = 0;
    BOOL ok = WinUsb_WritePipe(
        winusb_handle_,
        out_pipe_id_,
        const_cast<PUCHAR>(data),
        static_cast<ULONG>(length),
        &written,
        &ov);

    if (!ok) {
        DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            if (out_win32_error) *out_win32_error = err;
            return false;
        }

        DWORD wait_rc = WaitForSingleObject(write_event_, timeout_ms);
        if (wait_rc != WAIT_OBJECT_0) {
            CancelIoEx(file_handle_, &ov);
            ULONG dummy = 0;
            WinUsb_GetOverlappedResult(winusb_handle_, &ov, &dummy, TRUE);
            if (out_win32_error) {
                *out_win32_error = (wait_rc == WAIT_TIMEOUT) ? ERROR_SEM_TIMEOUT : GetLastError();
            }
            return false;
        }

        if (!WinUsb_GetOverlappedResult(winusb_handle_, &ov, &written, FALSE)) {
            if (out_win32_error) *out_win32_error = GetLastError();
            return false;
        }
    }

    if (written != static_cast<ULONG>(length)) {
        if (out_win32_error) *out_win32_error = ERROR_WRITE_FAULT;
        return false;
    }

    if (out_win32_error) *out_win32_error = ERROR_SUCCESS;
    return true;
}

} // namespace px_s1ud
