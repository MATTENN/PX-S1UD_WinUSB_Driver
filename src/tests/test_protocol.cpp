#include "../core/siano_protocol.h"
#include "../core/siano_tuner.h"
#include "../bondriver/IBonDriver2.h"

#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <vector>

namespace {

int g_failures = 0;

void Expect(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        g_failures++;
    }
}

#define EXPECT(x) Expect((x), #x, __LINE__)

void TestChannelFrequencies() {
    uint32_t freq = 0;
    EXPECT(px_s1ud::UhfChannelToFrequencyHz(13, freq));
    EXPECT(freq == 473142857u);
    EXPECT(px_s1ud::UhfChannelToFrequencyHz(27, freq));
    EXPECT(freq == 557142857u);
    EXPECT(px_s1ud::UhfChannelToFrequencyHz(62, freq));
    EXPECT(freq == 767142857u);
    EXPECT(!px_s1ud::UhfChannelToFrequencyHz(12, freq));
    EXPECT(!px_s1ud::UhfChannelToFrequencyHz(63, freq));

    EXPECT(px_s1ud::CatvChannelToFrequencyHz(13, freq));
    EXPECT(freq == 111142857u);
    EXPECT(px_s1ud::CatvChannelToFrequencyHz(23, freq));
    EXPECT(freq == 225142857u);
    EXPECT(px_s1ud::CatvChannelToFrequencyHz(24, freq));
    EXPECT(freq == 231142857u);
    EXPECT(!px_s1ud::CatvChannelToFrequencyHz(12, freq));
}

void TestFrameParsing() {
    // 1. Simple unsplit control response
    uint8_t simple[20] = {};
    px_s1ud::PackSmsHeader(simple, px_s1ud::SmsMsgType::GetVersionExRes, 11, 0, 20, 0);
    px_s1ud::SmsFrame frame{};
    EXPECT(px_s1ud::ParseSmsFrame(simple, sizeof(simple), 504, frame));
    EXPECT(frame.type == static_cast<uint16_t>(px_s1ud::SmsMsgType::GetVersionExRes));
    EXPECT(frame.offset == 0);
    EXPECT(frame.payload_offset == 8);
    EXPECT(frame.payload_length == 12);

    // 2. Split TS frame with alignment=504 and padding=(flags>>8)&3 = 2 => offset = 506
    std::vector<uint8_t> split(506 + 8 + 188 * 4, 0);
    uint16_t flags = static_cast<uint16_t>(px_s1ud::kSmsMsgHdrFlagSplitMsg | (2u << 8));
    px_s1ud::PackSmsHeader(split.data(), px_s1ud::SmsMsgType::DvbtBdaData, 11, 201,
                           static_cast<uint16_t>(8 + 188 * 4), flags);
    split[506 + 8] = 0x47;
    EXPECT(px_s1ud::ParseSmsFrame(split.data(), split.size(), 504, frame));
    EXPECT(frame.type == static_cast<uint16_t>(px_s1ud::SmsMsgType::DvbtBdaData));
    EXPECT(frame.offset == 506);
    EXPECT(frame.payload_offset == 514);
    EXPECT(frame.payload_length == 188 * 4);
    EXPECT(split[frame.payload_offset] == 0x47);

    // 3. Truncated / invalid frame must fail
    EXPECT(!px_s1ud::ParseSmsFrame(split.data(), 100, 504, frame));
}

void TestStatisticsParsing() {
    std::vector<uint8_t> payload(280, 0);
    // request_result = 0 at +0
    // full_size = 276 at +4+4 = +8
    // is_rf_locked = 1 at +4+8 = +12
    // is_demod_locked = 1 at +4+12 = +16
    // SNR = 26 dB at +4+20 = +24
    // RSSI = -55 dBm at +4+24 = +28
    // in_band_pwr = -48 dBm at +4+28 = +32
    // snr_full_res = 26.5 dB * 65536 at +4+260 = +264
    px_s1ud::PutLe32(payload.data() + 8, 276);
    px_s1ud::PutLe32(payload.data() + 12, 1);
    px_s1ud::PutLe32(payload.data() + 16, 1);
    px_s1ud::PutLe32(payload.data() + 24, 26);
    px_s1ud::PutLe32(payload.data() + 28, static_cast<uint32_t>(-55));
    px_s1ud::PutLe32(payload.data() + 32, static_cast<uint32_t>(-48));
    px_s1ud::PutLe32(payload.data() + 264, static_cast<uint32_t>(26.5 * 65536.0));

    px_s1ud::SmsSignalStats st{};
    EXPECT(px_s1ud::ParseStatisticsPayload(
        static_cast<uint16_t>(px_s1ud::SmsMsgType::GetStatisticsExRes),
        payload.data(), payload.size(), st));
    EXPECT(st.valid);
    EXPECT(st.rf_locked);
    EXPECT(st.demod_locked);
    EXPECT(std::fabs(st.snr_db - 26.5f) < 0.01f);
    EXPECT(st.rssi_dbm == -55);
    EXPECT(st.in_band_pwr_dbm == -48);
}

void TestFirmwareHeaderAndRingBuffer() {
    uint8_t fw[32] = {};
    px_s1ud::PutLe32(fw + 0, 0x12345678u);
    px_s1ud::PutLe32(fw + 4, 20u);
    px_s1ud::PutLe32(fw + 8, 0x00010000u);
    px_s1ud::SmsFirmwareHeader hdr{};
    EXPECT(px_s1ud::ParseFirmwareHeader(fw, sizeof(fw), hdr));
    EXPECT(hdr.checksum == 0x12345678u);
    EXPECT(hdr.length == 20u);
    EXPECT(hdr.start_address == 0x00010000u);

    px_s1ud::TsRingBuffer ring(4, 256);
    uint8_t sample[188] = {};
    sample[0] = 0x47;
    sample[1] = 0x1F;
    ring.Push(sample, sizeof(sample));
    EXPECT(ring.ReadyCount() == 1);
    EXPECT(ring.WaitForData(100) == WAIT_OBJECT_0);

    std::vector<uint8_t> out;
    size_t remain = 99;
    EXPECT(ring.Pop(out, &remain));
    EXPECT(out.size() == 188);
    EXPECT(out[0] == 0x47 && out[1] == 0x1F);
    EXPECT(remain == 0);
    EXPECT(ring.WaitForData(10) == WAIT_TIMEOUT);

    ring.SetDiscarding(true);
    ring.Push(sample, sizeof(sample));
    EXPECT(ring.ReadyCount() == 0);
}

void TestRealFirmwareIfPresent() {
    std::wstring fw_path = px_s1ud::SianoTuner::ResolveFirmwarePath(L"", L"");
    if (fw_path.empty()) {
        std::cout << "[INFO] Real isdbt_rio.inp not present, skipping real firmware header test.\n";
        return;
    }
    std::ifstream file(fw_path, std::ios::binary | std::ios::ate);
    EXPECT(static_cast<bool>(file));
    if (!file) return;
    std::streamsize sz = file.tellg();
    EXPECT(sz > 12);
    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> data(static_cast<size_t>(sz));
    EXPECT(static_cast<bool>(file.read(reinterpret_cast<char*>(data.data()), sz)));

    px_s1ud::SmsFirmwareHeader hdr{};
    EXPECT(px_s1ud::ParseFirmwareHeader(data.data(), data.size(), hdr));
    uint32_t sum32 = px_s1ud::ComputeFirmwareSum32(data.data() + 12, hdr.length);
    std::cout << "[INFO] Verified real firmware (" << sz << " bytes): header.length="
              << hdr.length << ", start=0x" << std::hex << hdr.start_address
              << ", checksum=0x" << hdr.checksum << ", sum32=0x" << sum32 << std::dec << "\n";
    EXPECT(hdr.length > 0 && hdr.length <= static_cast<uint32_t>(sz - 12));
}

void TestBonDriverAbiSmoke() {
    wchar_t exe_path[MAX_PATH * 2] = {};
    DWORD len = GetModuleFileNameW(nullptr, exe_path, static_cast<DWORD>(std::size(exe_path)));
    std::wstring dir(exe_path, len);
    size_t pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos) {
        dir = dir.substr(0, pos);
    }
    std::wstring dll_path = dir + L"\\BonDriver_PX_S1UD_WinUSB.dll";
    HMODULE mod = LoadLibraryW(dll_path.c_str());
    EXPECT(mod != nullptr);
    if (!mod) return;

    using CreateFn = IBonDriver* (*)();
    auto create_fn = reinterpret_cast<CreateFn>(GetProcAddress(mod, "CreateBonDriver"));
    EXPECT(create_fn != nullptr);
    if (create_fn) {
        IBonDriver* base = create_fn();
        EXPECT(base != nullptr);
        auto* bon2 = dynamic_cast<IBonDriver2*>(base);
        EXPECT(bon2 != nullptr);
        if (bon2) {
            EXPECT(bon2->IsTunerOpening() == FALSE);
            EXPECT(bon2->GetTunerName() != nullptr);
            EXPECT(bon2->EnumTuningSpace(0) != nullptr);
            EXPECT(wcscmp(bon2->EnumTuningSpace(0), L"UHF") == 0);
            EXPECT(bon2->EnumChannelName(0, 0) != nullptr);
            EXPECT(wcscmp(bon2->EnumChannelName(0, 0), L"13ch") == 0);
            EXPECT(bon2->EnumChannelName(0, 49) != nullptr);
            EXPECT(wcscmp(bon2->EnumChannelName(0, 49), L"62ch") == 0);
            EXPECT(bon2->EnumChannelName(0, 50) == nullptr);
            EXPECT(bon2->EnumTuningSpace(1) != nullptr);
            EXPECT(wcscmp(bon2->EnumTuningSpace(1), L"CATV") == 0);
            EXPECT(bon2->EnumChannelName(1, 0) != nullptr);
            EXPECT(wcscmp(bon2->EnumChannelName(1, 0), L"C13ch") == 0);
            EXPECT(bon2->GetCurSpace() == 0xFFFFFFFFu);
            EXPECT(bon2->GetCurChannel() == 0xFFFFFFFFu);
            EXPECT(bon2->GetSignalLevel() == 0.0f);
            bon2->Release();
        }
    }
    FreeLibrary(mod);
}

} // namespace

int main() {
    TestChannelFrequencies();
    TestFrameParsing();
    TestStatisticsParsing();
    TestFirmwareHeaderAndRingBuffer();
    TestRealFirmwareIfPresent();
    TestBonDriverAbiSmoke();

    if (g_failures > 0) {
        std::cerr << "Tests failed: " << g_failures << "\n";
        return 1;
    }
    std::cout << "All protocol and ring buffer tests passed.\n";
    return 0;
}
