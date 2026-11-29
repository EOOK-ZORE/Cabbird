#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace betterpose::mmd {

// ---- MP3 Frame Table: Exact Time <-> Byte Mapping (Fixes VBR / Xing Header Seek Drift) ----

constexpr size_t kMp3MaxFrames = 2000000;
constexpr uintmax_t kMp3MaxBytes = 256ULL * 1024ULL * 1024ULL;

struct Mp3FrameTable {
    std::vector<uint64_t> byteOffsets;  // byte offset of each MPEG Layer III frame
    std::vector<double> frameTimes;     // start time of each frame (seconds)
    double totalSeconds{};
    uint64_t fileBytes{};
    bool valid{};

    double TimeForByte(double offset) const noexcept {
        if (!valid || byteOffsets.size() < 2) return 0.0;
        if (offset <= static_cast<double>(byteOffsets.front())) return frameTimes.front();
        if (offset >= static_cast<double>(byteOffsets.back())) return totalSeconds;
        size_t low = 0;
        size_t high = byteOffsets.size() - 1;
        while (low < high) {
            const size_t mid = (low + high + 1) / 2;
            if (static_cast<double>(byteOffsets[mid]) <= offset) low = mid;
            else high = mid - 1;
        }
        const double span = static_cast<double>(byteOffsets[low + 1] - byteOffsets[low]);
        const double frac = (span > 0.0) ? ((offset - static_cast<double>(byteOffsets[low])) / span) : 0.0;
        return frameTimes[low] + frac * (frameTimes[low + 1] - frameTimes[low]);
    }

    double ByteForTime(double seconds) const noexcept {
        if (!valid || byteOffsets.size() < 2) return 0.0;
        if (seconds <= frameTimes.front()) return static_cast<double>(byteOffsets.front());
        if (seconds >= totalSeconds) return static_cast<double>(fileBytes);
        size_t low = 0;
        size_t high = frameTimes.size() - 1;
        while (low < high) {
            const size_t mid = (low + high + 1) / 2;
            if (frameTimes[mid] <= seconds) low = mid;
            else high = mid - 1;
        }
        const double span = frameTimes[low + 1] - frameTimes[low];
        const double frac = (span > 1e-9) ? ((seconds - frameTimes[low]) / span) : 0.0;
        return static_cast<double>(byteOffsets[low]) +
               frac * static_cast<double>(byteOffsets[low + 1] - byteOffsets[low]);
    }
};

// Parse MPEG Layer III frames from an in-memory MP3 buffer (pure, unit-testable, no I/O).
inline bool BuildMp3FrameTableFromBytes(const uint8_t* data, size_t size, Mp3FrameTable& out) {
    out = {};
    if (!data || size < 16 || size > kMp3MaxBytes) return false;

    static constexpr int kBitrateV1[16]{0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
    static constexpr int kBitrateV2[16]{0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
    static constexpr int kRateV1[4]{44100, 48000, 32000, 0};
    static constexpr int kRateV2[4]{22050, 24000, 16000, 0};
    static constexpr int kRateV25[4]{11025, 12000, 8000, 0};

    size_t pos = 0;
    // Skip ID3v2 header if present (10-byte header with 7-bit synchsafe size).
    if (size > 10 && data[0] == 'I' && data[1] == 'D' && data[2] == '3') {
        const uint32_t declared =
            (static_cast<uint32_t>(data[6] & 0x7Fu) << 21U) |
            (static_cast<uint32_t>(data[7] & 0x7Fu) << 14U) |
            (static_cast<uint32_t>(data[8] & 0x7Fu) << 7U) |
            static_cast<uint32_t>(data[9] & 0x7Fu);
        pos = 10U + static_cast<size_t>(declared);
        // Optional 10-byte ID3v2 footer flag (bit 4 of flags byte).
        if ((data[5] & 0x10u) != 0) pos += 10U;
    }

    // Scan forward briefly if padding bytes sit between ID3v2 and the first sync word.
    const size_t scanLimit = std::min(size, pos + 4096U);
    while (pos + 4 <= scanLimit) {
        if (data[pos] == 0xFF && (data[pos + 1] & 0xE0) == 0xE0 &&
            ((data[pos + 1] >> 1) & 0x03) == 1 && ((data[pos + 1] >> 3) & 0x03) != 1) {
            break;
        }
        ++pos;
    }

    double timeSec = 0.0;
    out.byteOffsets.reserve(16384);
    out.frameTimes.reserve(16384);
    while (pos + 4 <= size && out.byteOffsets.size() < kMp3MaxFrames) {
        const uint8_t* hdr = data + pos;
        if (hdr[0] != 0xFF || (hdr[1] & 0xE0) != 0xE0) break;
        const int version = (hdr[1] >> 3) & 0x03;  // 3=MPEG1, 2=MPEG2, 0=MPEG2.5, 1=reserved
        const int layer = (hdr[1] >> 1) & 0x03;    // 1=Layer III
        const int brIdx = (hdr[2] >> 4) & 0x0F;
        const int srIdx = (hdr[2] >> 2) & 0x03;
        const int pad = (hdr[2] >> 1) & 0x01;
        if (layer != 1 || version == 1 || srIdx == 3) break;

        const int bitrate = (version == 3 ? kBitrateV1 : kBitrateV2)[brIdx] * 1000;
        const int sampleRate = (version == 3) ? kRateV1[srIdx]
                                              : ((version == 2) ? kRateV2[srIdx] : kRateV25[srIdx]);
        if (bitrate <= 0 || sampleRate <= 0) break;

        const int samples = (version == 3) ? 1152 : 576;
        const size_t frameBytes =
            static_cast<size_t>(samples / 8) * static_cast<size_t>(bitrate) /
                static_cast<size_t>(sampleRate) +
            static_cast<size_t>(pad);
        if (frameBytes <= 4 || pos + frameBytes > size) break;

        out.byteOffsets.push_back(static_cast<uint64_t>(pos));
        out.frameTimes.push_back(timeSec);
        timeSec += static_cast<double>(samples) / static_cast<double>(sampleRate);
        pos += frameBytes;
    }

    out.totalSeconds = timeSec;
    out.fileBytes = static_cast<uint64_t>(size);
    out.valid = (out.byteOffsets.size() > 8 && timeSec > 0.25);
    return out.valid;
}

// Run on the Worker thread ONLY (reads file bytes from disk).
inline bool BuildMp3FrameTableFromFile(const std::filesystem::path& path, Mp3FrameTable& out) {
    out = {};
    std::error_code ec;
    const uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec || size < 16 || size > kMp3MaxBytes) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return false;
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!in.good()) return false;
    return BuildMp3FrameTableFromBytes(bytes.data(), bytes.size(), out);
}

// Find a sibling audio file next to a VMD/VPD file (exact stem first, then space-insensitive match).
// Run on the Worker thread ONLY.
inline std::filesystem::path FindSiblingAudioPath(const std::filesystem::path& motionPath) {
    std::error_code ec;
    const auto folder = motionPath.parent_path();
    if (folder.empty() || !std::filesystem::is_directory(folder, ec) || ec) return {};

    static constexpr std::array<const wchar_t*, 7> kAudioExts{
        L".mp3", L".wav", L".m4a", L".aac", L".ogg", L".wma", L".flac"
    };
    const std::wstring stem = motionPath.stem().wstring();
    if (stem.empty()) return {};

    for (const wchar_t* ext : kAudioExts) {
        const auto exact = folder / (stem + ext);
        if (std::filesystem::is_regular_file(exact, ec) && !ec) return exact;
    }

    auto normalizeStem = [](std::wstring s) {
        s.erase(std::remove_if(s.begin(), s.end(), [](wchar_t ch) {
            return ch == L' ' || ch == L'\t' || ch == L'\u3000';
        }), s.end());
        for (wchar_t& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
        return s;
    };
    const std::wstring wanted = normalizeStem(stem);

    for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec) || ec) continue;
        std::wstring ext = entry.path().extension().wstring();
        for (wchar_t& ch : ext) ch = static_cast<wchar_t>(std::towlower(ch));
        bool isAudio = false;
        for (const wchar_t* cand : kAudioExts) {
            if (ext == cand) { isAudio = true; break; }
        }
        if (!isAudio) continue;
        if (normalizeStem(entry.path().stem().wstring()) == wanted) {
            return entry.path();
        }
    }
    return {};
}

// ---- Audio-to-Motion Synchronization Constants & Soft-Sync Helper ----

constexpr double kMusicResyncIntervalSec = 1.0;
constexpr double kMusicSyncGain = 1.5;
constexpr double kMusicHardSnapSec = 3.0;
constexpr double kMusicSeekSettleSec = 0.20;
// Compensates MCI startup output latency before audible audio begins (measured ~150 ms).
constexpr double kMusicLeadSec = 0.15;

// Pulls animation clock smoothly toward the playing audio master clock without stuttering audio.
// Returns the adjusted animation time in seconds.
inline double SoftSyncMotionTimeToAudio(double motionSec, double audioPosSec,
                                        double audioOffsetSec, double dtSec) noexcept {
    const double audioMotionTime = audioPosSec - kMusicLeadSec - audioOffsetSec;
    if (audioMotionTime < 0.0) return motionSec;
    const double err = audioMotionTime - motionSec;
    if (std::fabs(err) > kMusicHardSnapSec) {
        return audioMotionTime;
    }
    if (std::fabs(err) > 1e-3 && dtSec > 0.0) {
        const double adjust = std::clamp(err * kMusicSyncGain, -0.25, 0.25);
        return std::max(0.0, motionSec + dtSec * adjust);
    }
    return motionSec;
}

// ---- WinMM MCI Music Player (Single-Thread Owned on the Game Thread) ----

class MusicPlayer {
public:
    MusicPlayer() = default;
    MusicPlayer(const MusicPlayer&) = delete;
    MusicPlayer& operator=(const MusicPlayer&) = delete;
    ~MusicPlayer() { Close(); }

    // Opens an audio track through MCI `mpegvideo` (supports volume + mute on MP3/WAV/M4A/etc.).
    // Caller should prebuild `prebuiltTable` on a Worker thread for .mp3 files so Open does no file read.
    bool Open(const std::filesystem::path& path, const std::string& utf8Path,
              const std::string& displayName, const Mp3FrameTable& prebuiltTable,
              std::string& error) {
        Close();
        error.clear();

        const std::wstring widePath = path.wstring();
        if (widePath.empty() || widePath.find(L'"') != std::wstring::npos) {
            error = "Invalid audio file path";
            return false;
        }

        const std::wstring base = L"cabbird_bp_music_" + std::to_wstring(GetCurrentProcessId());
        std::string lastErr;
        for (int attempt = 0; attempt < 4; ++attempt) {
            const std::wstring cand = (attempt == 0) ? base : (base + L"_" + std::to_wstring(attempt));
            std::string ignored;
            static_cast<void>(Command(L"close " + cand, ignored));

            std::string openErr;
            if (Command(L"open \"" + widePath + L"\" type mpegvideo alias " + cand, openErr)) {
                alias_ = cand;
                pathUtf8_ = utf8Path;
                name_ = displayName;
                appliedSpeed_ = 1.0;
                speedSupported_ = true;
                originTrueSec_ = 0.0;
                originDeviceMs_ = 0;
                frameTable_ = prebuiltTable;
                deviceRate_ = 0.0;

                static_cast<void>(Command(L"set " + alias_ + L" time format ms", ignored));
                if (volumePercent_ != 100) {
                    static_cast<void>(SetVolume(volumePercent_, ignored));
                }
                if (muted_) {
                    static_cast<void>(SetMuted(true, ignored));
                }
                if (frameTable_.valid) {
                    long long lenMs = 0;
                    if (Query(L"length", lenMs) && lenMs > 500) {
                        const double rate = static_cast<double>(frameTable_.fileBytes) /
                                            (static_cast<double>(lenMs) / 1000.0);
                        if (rate >= 1000.0 && rate <= 200000.0) {
                            deviceRate_ = rate;
                        }
                    }
                }
                cachedLengthSec_ = QueryLengthUncached();
                return true;
            }
            lastErr = std::move(openErr);
        }

        error = lastErr.empty() ? "Could not open audio file" : lastErr;
        return false;
    }

    void Close() noexcept {
        if (!alias_.empty()) {
            std::string ignored;
            static_cast<void>(Command(L"close " + alias_, ignored));
        }
        alias_.clear();
        pathUtf8_.clear();
        name_.clear();
        frameTable_ = {};
        deviceRate_ = 0.0;
        originTrueSec_ = 0.0;
        originDeviceMs_ = 0;
        cachedLengthSec_ = 0.0;
        appliedSpeed_ = 1.0;
        speedSupported_ = true;
    }

    bool PlayFrom(double seconds, std::string& error) {
        if (alias_.empty()) return false;
        const double pos = ClampToTrack(seconds);
        const long long devMs = DeviceMilliseconds(pos);
        originTrueSec_ = pos;
        originDeviceMs_ = devMs;
        return Command(L"play " + alias_ + L" from " + std::to_wstring(devMs), error);
    }

    bool Pause(std::string& error) {
        if (alias_.empty()) return false;
        return Command(L"pause " + alias_, error);
    }

    bool Stop(std::string& error) {
        if (alias_.empty()) return false;
        static_cast<void>(Command(L"stop " + alias_, error));
        originTrueSec_ = 0.0;
        originDeviceMs_ = 0;
        return Command(L"seek " + alias_ + L" to start", error);
    }

    bool SetMuted(bool muted, std::string& error) {
        muted_ = muted;
        if (alias_.empty()) return true;
        return Command(L"setaudio " + alias_ + (muted ? L" off" : L" on"), error);
    }

    bool SetVolume(int percent, std::string& error) {
        volumePercent_ = std::clamp(percent, 0, 100);
        if (alias_.empty()) return true;
        return Command(L"setaudio " + alias_ + L" volume to " + std::to_wstring(volumePercent_ * 10), error);
    }

    bool SetSpeed(double speed, std::string& error) {
        if (alias_.empty()) return true;
        const double clamped = std::clamp(speed, 0.25, 2.0);
        if (std::fabs(clamped - appliedSpeed_) <= 1e-4) return true;
        if (!speedSupported_) return false;
        const int milli = static_cast<int>(std::llround(clamped * 1000.0));
        if (!Command(L"set " + alias_ + L" speed " + std::to_wstring(milli), error)) {
            speedSupported_ = false;
            return false;
        }
        appliedSpeed_ = clamped;
        return true;
    }

    double Position() const {
        long long ms = 0;
        if (!Query(L"position", ms)) return 0.0;
        const double rawSec = static_cast<double>(ms) / 1000.0;
        if (frameTable_.valid) {
            const double val = originTrueSec_ + rawSec - static_cast<double>(originDeviceMs_) / 1000.0;
            return std::clamp(val, 0.0, frameTable_.totalSeconds);
        }
        return std::max(0.0, rawSec);
    }

    double Length() const noexcept { return cachedLengthSec_; }

    bool IsPlaying() const {
        if (alias_.empty()) return false;
        wchar_t reply[32]{};
        const std::wstring cmd = L"status " + alias_ + L" mode";
        if (mciSendStringW(cmd.c_str(), reply, static_cast<UINT>(std::size(reply)), nullptr) != 0) {
            return false;
        }
        return std::wstring_view(reply) == L"playing";
    }

    bool IsOpened() const noexcept { return !alias_.empty(); }
    bool IsMuted() const noexcept { return muted_; }
    int Volume() const noexcept { return volumePercent_; }
    const std::string& PathUtf8() const noexcept { return pathUtf8_; }
    const std::string& Name() const noexcept { return name_; }

private:
    double QueryLengthUncached() const {
        if (frameTable_.valid) return frameTable_.totalSeconds;
        long long ms = 0;
        if (!Query(L"length", ms) || ms <= 0) return 0.0;
        return static_cast<double>(ms) / 1000.0;
    }

    long long DeviceMilliseconds(double seconds) const noexcept {
        const double clamped = std::max(0.0, seconds);
        if (frameTable_.valid && deviceRate_ > 0.0) {
            return static_cast<long long>(frameTable_.ByteForTime(clamped) * 1000.0 / deviceRate_);
        }
        return static_cast<long long>(clamped * 1000.0);
    }

    double ClampToTrack(double seconds) const noexcept {
        if (cachedLengthSec_ > 0.1) {
            return std::clamp(seconds, 0.0, cachedLengthSec_ - 0.05);
        }
        return std::max(0.0, seconds);
    }

    static std::string WideToUtf8Local(std::wstring_view w) {
        if (w.empty()) return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        if (n <= 0) return {};
        std::string out(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
        return out;
    }

    bool Command(const std::wstring& cmd, std::string& error) const {
        wchar_t reply[128]{};
        const MCIERROR code = mciSendStringW(cmd.c_str(), reply, static_cast<UINT>(std::size(reply)), nullptr);
        if (code == 0) return true;
        wchar_t text[256]{};
        if (mciGetErrorStringW(code, text, static_cast<UINT>(std::size(text))) != 0) {
            error = WideToUtf8Local(text);
        } else {
            error = "MCI error " + std::to_string(static_cast<unsigned long>(code));
        }
        return false;
    }

    bool Query(const wchar_t* what, long long& out) const {
        if (alias_.empty()) return false;
        wchar_t reply[64]{};
        const std::wstring cmd = L"status " + alias_ + L" " + what;
        if (mciSendStringW(cmd.c_str(), reply, static_cast<UINT>(std::size(reply)), nullptr) != 0) {
            return false;
        }
        out = _wcstoi64(reply, nullptr, 10);
        return true;
    }

    std::wstring alias_;
    std::string pathUtf8_;
    std::string name_;
    Mp3FrameTable frameTable_;
    double deviceRate_{};
    double originTrueSec_{};
    long long originDeviceMs_{};
    double cachedLengthSec_{};
    bool muted_{};
    int volumePercent_{100};
    double appliedSpeed_{1.0};
    bool speedSupported_{true};
};

}  // namespace betterpose::mmd
