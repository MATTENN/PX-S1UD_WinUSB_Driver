#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace px_s1ud {

// Supported Siano RIO USB IDs (PX-S1UD and compatible Siano RIO devices)
inline constexpr uint16_t kVidPlex = 0x3275;
inline constexpr uint16_t kPidPxS1ud = 0x0080;
inline constexpr uint16_t kVidSiano = 0x187F;
inline constexpr uint16_t kPidSianoRio0600 = 0x0600;
inline constexpr uint16_t kPidSianoRio0302 = 0x0302;

inline constexpr size_t kSmsHeaderSize = 8;
inline constexpr size_t kSmsMaxPayloadSize = 240;
inline constexpr size_t kSmsMaxMessageSize = kSmsHeaderSize + 4 + kSmsMaxPayloadSize;
inline constexpr uint16_t kSmsMsgHdrFlagSplitMsg = 0x0004;

inline constexpr uint8_t kSmsHifTask = 11;
inline constexpr uint8_t kSmsDvbtBdaControlMsgId = 201;

inline constexpr int kDeviceModeNone = -1;
inline constexpr int kDeviceModeIsdbtBda = 6;
inline constexpr uint32_t kBwIsdbt13Seg = 8;
inline constexpr uint16_t kPidCatchAll = 0x2000;

enum class SmsMsgType : uint16_t {
    InitDeviceReq         = 578,
    InitDeviceRes         = 579,
    AddPidFilterReq       = 601,
    AddPidFilterRes       = 602,
    RemovePidFilterReq    = 603,
    RemovePidFilterRes    = 604,
    GetStatisticsReq      = 615,
    GetStatisticsRes      = 616,
    GetStatisticsExReq    = 653,
    GetStatisticsExRes    = 654,
    DataDownloadReq       = 660,
    DataDownloadRes       = 661,
    DataValidityReq       = 662,
    DataValidityRes       = 663,
    SwDownloadTriggerReq  = 664,
    SwDownloadTriggerRes  = 665,
    GetVersionExReq       = 668,
    GetVersionExRes       = 669,
    DvbtBdaData           = 693,
    SwReloadStartReq      = 702,
    SwReloadStartRes      = 703,
    SwReloadExecReq       = 704,
    SwReloadExecRes       = 705,
    IsdbtTuneReq          = 776,
    IsdbtTuneRes          = 777,
    SignalDetectedInd     = 827,
    NoSignalInd           = 828,
};

struct SmsMsgHeader {
    uint16_t type = 0;
    uint8_t src_id = 0;
    uint8_t dst_id = 0;
    uint16_t length = 0;
    uint16_t flags = 0;
};

struct SmsFrame {
    uint16_t type = 0;
    uint16_t length = 0;
    uint16_t flags = 0;
    size_t offset = 0;
    size_t payload_offset = 0;
    size_t payload_length = 0;
};

struct SmsFirmwareHeader {
    uint32_t checksum = 0;
    uint32_t length = 0;
    uint32_t start_address = 0;
};

struct SmsVersionInfo {
    uint16_t chip_model = 0;
    uint8_t firmware_id = 0xFF;
    uint8_t supported_protocols = 0;
    uint8_t app_major = 0;
    uint8_t app_minor = 0;
    uint8_t app_patch = 0;
    uint16_t rom_version = 0; // (rom_major << 8) | rom_minor
    bool valid = false;

    int current_mode() const {
        return firmware_id == 0xFF ? kDeviceModeNone : static_cast<int>(firmware_id);
    }
};

struct SmsSignalStats {
    bool valid = false;
    bool rf_locked = false;
    bool demod_locked = false;
    float snr_db = 0.0f;
    int32_t rssi_dbm = 0;
    int32_t in_band_pwr_dbm = 0;
    int32_t carrier_offset_hz = 0;
    uint32_t frequency_hz = 0;
};

bool IsSupportedRioDevice(uint16_t vid, uint16_t pid);
const char* SupportedDeviceModelName(uint16_t vid, uint16_t pid);

uint16_t GetLe16(const uint8_t* p);
uint32_t GetLe32(const uint8_t* p);
int32_t GetLeS32(const uint8_t* p);
void PutLe16(uint8_t* p, uint16_t v);
void PutLe32(uint8_t* p, uint32_t v);

void PackSmsHeader(uint8_t* buf, SmsMsgType type, uint8_t src, uint8_t dst,
                   uint16_t length, uint16_t flags = 0);
bool UnpackSmsHeader(const uint8_t* buf, size_t size, SmsMsgHeader& out);
bool ParseSmsFrame(const uint8_t* buf, size_t actual_length,
                   size_t response_alignment, SmsFrame& out);

bool ParseFirmwareHeader(const uint8_t* buf, size_t size, SmsFirmwareHeader& out);
uint32_t ComputeFirmwareSum32(const uint8_t* payload, size_t length);

bool ParseVersionExPayload(const uint8_t* payload, size_t payload_length,
                           SmsVersionInfo& out);
bool ParseStatisticsPayload(uint16_t msg_type, const uint8_t* payload,
                            size_t payload_length, SmsSignalStats& out);

// Japanese ISDB-T channel frequency calculators
// UHF physical channel: 13..62
bool UhfChannelToFrequencyHz(uint32_t channel, uint32_t& frequency_hz);
// CATV channel: 13..63 (C13..C63)
bool CatvChannelToFrequencyHz(uint32_t catv_channel, uint32_t& frequency_hz);

const char* SmsMsgTypeName(uint16_t type);

} // namespace px_s1ud
