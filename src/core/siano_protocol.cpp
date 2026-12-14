#include "siano_protocol.h"

#include <cstring>

namespace px_s1ud {

bool IsSupportedRioDevice(uint16_t vid, uint16_t pid) {
    return (vid == kVidPlex && pid == kPidPxS1ud) ||
           (vid == kVidSiano && pid == kPidSianoRio0600) ||
           (vid == kVidSiano && pid == kPidSianoRio0302);
}

const char* SupportedDeviceModelName(uint16_t vid, uint16_t pid) {
    if (vid == kVidPlex && pid == kPidPxS1ud) {
        return "PLEX PX-S1UD";
    }
    if (vid == kVidSiano && pid == kPidSianoRio0600) {
        return "Siano RIO (0600)";
    }
    if (vid == kVidSiano && pid == kPidSianoRio0302) {
        return "Siano RIO (0302)";
    }
    return "Unknown USB Device";
}

uint16_t GetLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) |
           (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t GetLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

int32_t GetLeS32(const uint8_t* p) {
    uint32_t u = GetLe32(p);
    int32_t s = 0;
    std::memcpy(&s, &u, sizeof(s));
    return s;
}

void PutLe16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void PutLe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void PackSmsHeader(uint8_t* buf, SmsMsgType type, uint8_t src, uint8_t dst,
                   uint16_t length, uint16_t flags) {
    PutLe16(buf + 0, static_cast<uint16_t>(type));
    buf[2] = src;
    buf[3] = dst;
    PutLe16(buf + 4, length);
    PutLe16(buf + 6, flags);
}

bool UnpackSmsHeader(const uint8_t* buf, size_t size, SmsMsgHeader& out) {
    if (!buf || size < kSmsHeaderSize) {
        return false;
    }
    out.type = GetLe16(buf + 0);
    out.src_id = buf[2];
    out.dst_id = buf[3];
    out.length = GetLe16(buf + 4);
    out.flags = GetLe16(buf + 6);
    return true;
}

bool ParseSmsFrame(const uint8_t* buf, size_t actual_length,
                   size_t response_alignment, SmsFrame& out) {
    SmsMsgHeader hdr{};
    if (!UnpackSmsHeader(buf, actual_length, hdr)) {
        return false;
    }
    if (hdr.length < kSmsHeaderSize) {
        return false;
    }

    size_t offset = 0;
    if ((hdr.flags & kSmsMsgHdrFlagSplitMsg) != 0 && response_alignment != 0) {
        offset = response_alignment + ((hdr.flags >> 8) & 0x3u);
    }
    if (offset > actual_length || hdr.length > actual_length - offset) {
        return false;
    }

    out.type = hdr.type;
    out.length = hdr.length;
    out.flags = hdr.flags;
    out.offset = offset;
    out.payload_offset = offset + kSmsHeaderSize;
    out.payload_length = static_cast<size_t>(hdr.length) - kSmsHeaderSize;
    return true;
}

bool ParseFirmwareHeader(const uint8_t* buf, size_t size, SmsFirmwareHeader& out) {
    if (!buf || size < 12) {
        return false;
    }
    out.checksum = GetLe32(buf + 0);
    out.length = GetLe32(buf + 4);
    out.start_address = GetLe32(buf + 8);
    if (static_cast<uint64_t>(out.length) > static_cast<uint64_t>(size - 12)) {
        return false;
    }
    return true;
}

uint32_t ComputeFirmwareSum32(const uint8_t* payload, size_t length) {
    uint32_t sum = 0;
    for (size_t i = 0; i + 4 <= length; i += 4) {
        sum += GetLe32(payload + i);
    }
    return sum;
}

bool ParseVersionExPayload(const uint8_t* payload, size_t payload_length,
                           SmsVersionInfo& out) {
    if (!payload || payload_length < 12) {
        return false;
    }
    out.chip_model = GetLe16(payload + 0);
    out.firmware_id = payload[4];
    out.supported_protocols = payload[5];
    out.app_major = payload[6];
    out.app_minor = payload[7];
    out.app_patch = payload[8];
    out.rom_version = static_cast<uint16_t>((static_cast<uint16_t>(payload[10]) << 8) | payload[11]);
    out.valid = true;
    return true;
}

bool ParseStatisticsPayload(uint16_t msg_type, const uint8_t* payload,
                            size_t payload_length, SmsSignalStats& out) {
    if (!payload) {
        return false;
    }

    // MSG_SMS_GET_STATISTICS_EX_RES begins with u32 request_result, followed by struct sms_isdbt_stats_ex
    // MSG_SMS_GET_STATISTICS_RES for ISDB-T begins directly with struct sms_isdbt_stats
    size_t base = 0;
    bool is_ex = false;
    if (msg_type == static_cast<uint16_t>(SmsMsgType::GetStatisticsExRes)) {
        if (payload_length < 4 + 40) {
            return false;
        }
        base = 4;
        is_ex = true;
    } else if (msg_type == static_cast<uint16_t>(SmsMsgType::GetStatisticsRes)) {
        if (payload_length < 40) {
            return false;
        }
        base = 0;
        is_ex = false;
    } else {
        return false;
    }

    // Offsets inside sms_isdbt_stats / sms_isdbt_stats_ex:
    // +0:  statistics_type (u32)
    // +4:  full_size (u32)
    // +8:  is_rf_locked (u32)
    // +12: is_demod_locked (u32)
    // +16: is_external_lna_on (u32)
    // +20: SNR (s32, dB)
    // +24: RSSI (s32, dBm)
    // +28: in_band_pwr (s32, dBm)
    // +32: carrier_offset (s32, Hz)
    // +36: frequency (u32, Hz)
    const uint8_t* s = payload + base;
    out.rf_locked = GetLe32(s + 8) != 0;
    out.demod_locked = GetLe32(s + 12) != 0;

    int32_t snr_int = GetLeS32(s + 20);
    float snr_db = (snr_int > 0 && snr_int < 100) ? static_cast<float>(snr_int) : 0.0f;

    // Some firmware revisions report full_size == 276 with snr_full_res at +260 (dB * 65536).
    // Newer RIO firmware (e.g. PX-S1UD isdbt_rio.inp) reports full_size == 284 where +260 differs;
    // only use snr_full_res when full_size matches the 276-byte layout and value agrees with SNR.
    uint32_t full_size = GetLe32(s + 4);
    if (is_ex && full_size == 276 && payload_length >= base + 264) {
        uint32_t snr_full_res = GetLe32(s + 260);
        if (snr_full_res > 0 && snr_full_res < (100u * 65536u)) {
            snr_db = static_cast<float>(snr_full_res) / 65536.0f;
        }
    }

    out.snr_db = out.demod_locked ? snr_db : 0.0f;
    out.rssi_dbm = GetLeS32(s + 24);
    out.in_band_pwr_dbm = GetLeS32(s + 28);
    out.carrier_offset_hz = GetLeS32(s + 32);
    out.frequency_hz = GetLe32(s + 36);
    out.valid = true;
    return true;
}

bool UhfChannelToFrequencyHz(uint32_t channel, uint32_t& frequency_hz) {
    if (channel < 13 || channel > 62) {
        return false;
    }
    uint64_t freq = (static_cast<uint64_t>(channel) * 6u + 395u) * 1000000u + 142857u;
    frequency_hz = static_cast<uint32_t>(freq);
    return true;
}

bool CatvChannelToFrequencyHz(uint32_t catv_channel, uint32_t& frequency_hz) {
    if (catv_channel < 13 || catv_channel > 63) {
        return false;
    }
    if (catv_channel <= 22) {
        frequency_hz = (catv_channel - 13u) * 6000000u + 111142857u;
    } else if (catv_channel == 23) {
        frequency_hz = 225142857u;
    } else {
        frequency_hz = (catv_channel - 24u) * 6000000u + 231142857u;
    }
    return true;
}

const char* SmsMsgTypeName(uint16_t type) {
    switch (static_cast<SmsMsgType>(type)) {
    case SmsMsgType::InitDeviceReq: return "MSG_SMS_INIT_DEVICE_REQ";
    case SmsMsgType::InitDeviceRes: return "MSG_SMS_INIT_DEVICE_RES";
    case SmsMsgType::AddPidFilterReq: return "MSG_SMS_ADD_PID_FILTER_REQ";
    case SmsMsgType::AddPidFilterRes: return "MSG_SMS_ADD_PID_FILTER_RES";
    case SmsMsgType::RemovePidFilterReq: return "MSG_SMS_REMOVE_PID_FILTER_REQ";
    case SmsMsgType::RemovePidFilterRes: return "MSG_SMS_REMOVE_PID_FILTER_RES";
    case SmsMsgType::GetStatisticsReq: return "MSG_SMS_GET_STATISTICS_REQ";
    case SmsMsgType::GetStatisticsRes: return "MSG_SMS_GET_STATISTICS_RES";
    case SmsMsgType::GetStatisticsExReq: return "MSG_SMS_GET_STATISTICS_EX_REQ";
    case SmsMsgType::GetStatisticsExRes: return "MSG_SMS_GET_STATISTICS_EX_RES";
    case SmsMsgType::DataDownloadReq: return "MSG_SMS_DATA_DOWNLOAD_REQ";
    case SmsMsgType::DataDownloadRes: return "MSG_SMS_DATA_DOWNLOAD_RES";
    case SmsMsgType::DataValidityReq: return "MSG_SMS_DATA_VALIDITY_REQ";
    case SmsMsgType::DataValidityRes: return "MSG_SMS_DATA_VALIDITY_RES";
    case SmsMsgType::SwDownloadTriggerReq: return "MSG_SMS_SWDOWNLOAD_TRIGGER_REQ";
    case SmsMsgType::SwDownloadTriggerRes: return "MSG_SMS_SWDOWNLOAD_TRIGGER_RES";
    case SmsMsgType::GetVersionExReq: return "MSG_SMS_GET_VERSION_EX_REQ";
    case SmsMsgType::GetVersionExRes: return "MSG_SMS_GET_VERSION_EX_RES";
    case SmsMsgType::DvbtBdaData: return "MSG_SMS_DVBT_BDA_DATA";
    case SmsMsgType::SwReloadStartReq: return "MSG_SW_RELOAD_START_REQ";
    case SmsMsgType::SwReloadStartRes: return "MSG_SW_RELOAD_START_RES";
    case SmsMsgType::SwReloadExecReq: return "MSG_SW_RELOAD_EXEC_REQ";
    case SmsMsgType::SwReloadExecRes: return "MSG_SW_RELOAD_EXEC_RES";
    case SmsMsgType::IsdbtTuneReq: return "MSG_SMS_ISDBT_TUNE_REQ";
    case SmsMsgType::IsdbtTuneRes: return "MSG_SMS_ISDBT_TUNE_RES";
    case SmsMsgType::SignalDetectedInd: return "MSG_SMS_SIGNAL_DETECTED_IND";
    case SmsMsgType::NoSignalInd: return "MSG_SMS_NO_SIGNAL_IND";
    default: return "UNKNOWN";
    }
}

} // namespace px_s1ud
