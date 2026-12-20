#include "runtime/ps2_host_audio.h"
#include "ps2_host_backend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace
{
    constexpr uint32_t kPlaybackRingFrames = 32768u; // ~682 ms at 48 kHz
    constexpr uint32_t kDiagRingFrames = 131072u;    // ~2.73 s at 48 kHz

    bool isEnvTruthy(const char *name)
    {
        const char *value = std::getenv(name);
        return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
    }

    struct SpscFrameRing
    {
        std::vector<int16_t> data;
        uint32_t capacityFrames = 0u;
        uint32_t mask = 0u;
        alignas(64) std::atomic<uint64_t> writeFrame{0u};
        alignas(64) std::atomic<uint64_t> readFrame{0u};

        void init(uint32_t pow2Frames)
        {
            capacityFrames = pow2Frames;
            mask = pow2Frames - 1u;
            data.assign(static_cast<size_t>(pow2Frames) * PS2HostAudio::kChannels, 0);
            writeFrame.store(0u, std::memory_order_relaxed);
            readFrame.store(0u, std::memory_order_relaxed);
        }

        uint32_t push(const int16_t *stereo, uint32_t frames, std::atomic<uint64_t> &dropped) noexcept
        {
            if (capacityFrames == 0u || !stereo || frames == 0u)
                return 0u;

            const uint64_t w = writeFrame.load(std::memory_order_relaxed);
            const uint64_t r = readFrame.load(std::memory_order_acquire);
            const uint64_t used = w - r;
            const uint64_t avail = (used < capacityFrames) ? (capacityFrames - used) : 0u;
            const uint32_t toWrite = static_cast<uint32_t>(std::min<uint64_t>(frames, avail));

            if (toWrite > 0u)
            {
                const uint32_t idx = static_cast<uint32_t>(w & mask);
                const uint32_t first = std::min(toWrite, capacityFrames - idx);
                const uint32_t second = toWrite - first;
                std::memcpy(&data[static_cast<size_t>(idx) * PS2HostAudio::kChannels],
                            stereo,
                            static_cast<size_t>(first) * PS2HostAudio::kChannels * sizeof(int16_t));
                if (second > 0u)
                {
                    std::memcpy(&data[0],
                                stereo + static_cast<size_t>(first) * PS2HostAudio::kChannels,
                                static_cast<size_t>(second) * PS2HostAudio::kChannels * sizeof(int16_t));
                }
                writeFrame.store(w + toWrite, std::memory_order_release);
            }

            if (toWrite < frames)
            {
                dropped.fetch_add(frames - toWrite, std::memory_order_relaxed);
            }
            return toWrite;
        }

        uint32_t pop(int16_t *dst, uint32_t frames) noexcept
        {
            if (capacityFrames == 0u || !dst || frames == 0u)
                return 0u;

            const uint64_t r = readFrame.load(std::memory_order_relaxed);
            const uint64_t w = writeFrame.load(std::memory_order_acquire);
            const uint64_t avail = w - r;
            const uint32_t toRead = static_cast<uint32_t>(std::min<uint64_t>(frames, avail));

            if (toRead > 0u)
            {
                const uint32_t idx = static_cast<uint32_t>(r & mask);
                const uint32_t first = std::min(toRead, capacityFrames - idx);
                const uint32_t second = toRead - first;
                std::memcpy(dst,
                            &data[static_cast<size_t>(idx) * PS2HostAudio::kChannels],
                            static_cast<size_t>(first) * PS2HostAudio::kChannels * sizeof(int16_t));
                if (second > 0u)
                {
                    std::memcpy(dst + static_cast<size_t>(first) * PS2HostAudio::kChannels,
                                &data[0],
                                static_cast<size_t>(second) * PS2HostAudio::kChannels * sizeof(int16_t));
                }
                readFrame.store(r + toRead, std::memory_order_release);
            }
            return toRead;
        }

        uint64_t fillFrames() const noexcept
        {
            const uint64_t w = writeFrame.load(std::memory_order_acquire);
            const uint64_t r = readFrame.load(std::memory_order_acquire);
            return w - r;
        }
    };

    void writeLe32(uint8_t *dst, uint32_t v) noexcept
    {
        dst[0] = static_cast<uint8_t>(v & 0xFFu);
        dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    }

    void writeLe16(uint8_t *dst, uint16_t v) noexcept
    {
        dst[0] = static_cast<uint8_t>(v & 0xFFu);
        dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    }

    std::atomic<void *> g_activeCallbackTarget{nullptr};
}

struct PS2HostAudio::Impl
{
    SpscFrameRing playbackRing;
    SpscFrameRing diagRing;

    std::atomic<bool> initialized{false};
    std::atomic<bool> streamActive{false};
    std::atomic<bool> diagActive{false};
    std::atomic<bool> hasProducedAudio{false};
    std::atomic<float> masterVolume{1.0f};
    std::atomic<bool> muted{false};
    std::atomic<bool> focusMuted{false};

    std::atomic<uint64_t> overrunFrames{0u};
    std::atomic<uint64_t> underrunFrames{0u};
    std::atomic<uint64_t> postAudioUnderrunFrames{0u};
    std::atomic<uint64_t> playedFrames{0u};
    std::atomic<uint64_t> diagDroppedFrames{0u};

#if !defined(PLATFORM_VITA)
    AudioStream stream{};
    bool streamLoaded = false;
#endif

    bool traceAudio = false;
    std::string dumpPath;
    std::FILE *dumpFile = nullptr;
    uint64_t dumpDataBytes = 0u;
    uint64_t lastHeaderFlushBytes = 0u;

    uint64_t totalFrames = 0u;
    uint64_t nonZeroFrames = 0u;
    int32_t peakAbs = 0;
    double sumSquares = 0.0;

    uint64_t intervalFrames = 0u;
    uint64_t intervalNonZeroFrames = 0u;
    int32_t intervalPeakAbs = 0;
    double intervalSumSquares = 0.0;

    std::chrono::steady_clock::time_point startTime{};
    std::chrono::steady_clock::time_point lastTraceTime{};

    void onAudioCallback(int16_t *outStereo, uint32_t frames) noexcept
    {
        if (!outStereo || frames == 0u)
            return;

        const uint32_t got = playbackRing.pop(outStereo, frames);
        if (got > 0u)
        {
            playedFrames.fetch_add(got, std::memory_order_relaxed);
            const bool isSilent = muted.load(std::memory_order_relaxed) ||
                                  focusMuted.load(std::memory_order_relaxed);
            const float gain = isSilent ? 0.0f : std::clamp(masterVolume.load(std::memory_order_relaxed), 0.0f, 1.0f);
            if (gain <= 0.0001f)
            {
                std::memset(outStereo, 0, static_cast<size_t>(got) * kChannels * sizeof(int16_t));
            }
            else if (gain < 0.9999f)
            {
                const size_t totalSamples = static_cast<size_t>(got) * kChannels;
                for (size_t i = 0u; i < totalSamples; ++i)
                {
                    const int32_t scaled = static_cast<int32_t>(std::lround(static_cast<float>(outStereo[i]) * gain));
                    outStereo[i] = static_cast<int16_t>(std::clamp(scaled, -32768, 32767));
                }
            }
        }
        if (got < frames)
        {
            const uint32_t missing = frames - got;
            std::memset(outStereo + static_cast<size_t>(got) * kChannels,
                        0,
                        static_cast<size_t>(missing) * kChannels * sizeof(int16_t));
            underrunFrames.fetch_add(missing, std::memory_order_relaxed);
            if (hasProducedAudio.load(std::memory_order_relaxed))
            {
                postAudioUnderrunFrames.fetch_add(missing, std::memory_order_relaxed);
            }
        }
    }

    static void raylibCallback(void *bufferData, unsigned int frames)
    {
        Impl *self = static_cast<Impl *>(g_activeCallbackTarget.load(std::memory_order_acquire));
        if (!self || !self->streamActive.load(std::memory_order_acquire))
        {
            if (bufferData && frames > 0u)
            {
                std::memset(bufferData, 0, static_cast<size_t>(frames) * kChannels * sizeof(int16_t));
            }
            return;
        }
        self->onAudioCallback(static_cast<int16_t *>(bufferData), frames);
    }

    bool openWavDump()
    {
        if (dumpPath.empty())
            return false;
        dumpFile = std::fopen(dumpPath.c_str(), "wb");
        if (!dumpFile)
        {
            std::fprintf(stderr, "[host-audio] failed to open WAV dump '%s'\n", dumpPath.c_str());
            return false;
        }

        uint8_t header[44]{};
        std::memcpy(header + 0, "RIFF", 4);
        writeLe32(header + 4, 36u);
        std::memcpy(header + 8, "WAVE", 4);
        std::memcpy(header + 12, "fmt ", 4);
        writeLe32(header + 16, 16u);
        writeLe16(header + 20, 1u); // PCM
        writeLe16(header + 22, static_cast<uint16_t>(kChannels));
        writeLe32(header + 24, kSampleRate);
        writeLe32(header + 28, kSampleRate * kChannels * sizeof(int16_t));
        writeLe16(header + 32, static_cast<uint16_t>(kChannels * sizeof(int16_t)));
        writeLe16(header + 34, 16u);
        std::memcpy(header + 36, "data", 4);
        writeLe32(header + 40, 0u);
        std::fwrite(header, 1, sizeof(header), dumpFile);
        std::fflush(dumpFile);
        dumpDataBytes = 0u;
        lastHeaderFlushBytes = 0u;
        std::fprintf(stderr, "[host-audio] dumping %u Hz stereo WAV to '%s'\n",
                     kSampleRate, dumpPath.c_str());
        return true;
    }

    void patchWavHeaderAndFlush()
    {
        if (!dumpFile)
            return;
        const uint32_t dataSize32 = static_cast<uint32_t>(
            std::min<uint64_t>(dumpDataBytes, 0xFFFFFFFFull - 36ull));
        const uint32_t riffSize32 = 36u + dataSize32;
        uint8_t buf[4]{};

        if (std::fseek(dumpFile, 4, SEEK_SET) == 0)
        {
            writeLe32(buf, riffSize32);
            std::fwrite(buf, 1, 4, dumpFile);
        }
        if (std::fseek(dumpFile, 40, SEEK_SET) == 0)
        {
            writeLe32(buf, dataSize32);
            std::fwrite(buf, 1, 4, dumpFile);
        }
        std::fseek(dumpFile, 0, SEEK_END);
        std::fflush(dumpFile);
        lastHeaderFlushBytes = dumpDataBytes;
    }

    void drainDiagnostics(bool forceTracePrint, bool isFinal)
    {
        if (!diagActive.load(std::memory_order_acquire))
            return;

        int16_t chunk[4096 * kChannels];
        for (;;)
        {
            const uint32_t popped = diagRing.pop(chunk, 4096u);
            if (popped == 0u)
                break;

            for (uint32_t i = 0u; i < popped; ++i)
            {
                const int32_t l = chunk[i * 2u];
                const int32_t r = chunk[i * 2u + 1u];
                const int32_t absL = l < 0 ? -l : l;
                const int32_t absR = r < 0 ? -r : r;
                const int32_t framePeak = std::max(absL, absR);
                if (l != 0 || r != 0)
                {
                    ++nonZeroFrames;
                    ++intervalNonZeroFrames;
                }
                peakAbs = std::max(peakAbs, framePeak);
                intervalPeakAbs = std::max(intervalPeakAbs, framePeak);
                const double dL = static_cast<double>(l);
                const double dR = static_cast<double>(r);
                const double sq = dL * dL + dR * dR;
                sumSquares += sq;
                intervalSumSquares += sq;
            }
            totalFrames += popped;
            intervalFrames += popped;

            if (dumpFile)
            {
                const size_t bytes = static_cast<size_t>(popped) * kChannels * sizeof(int16_t);
                std::fwrite(chunk, 1, bytes, dumpFile);
                dumpDataBytes += bytes;
            }
        }

        if (dumpFile && (isFinal || (dumpDataBytes - lastHeaderFlushBytes) >= (24000ull * kChannels * sizeof(int16_t))))
        {
            patchWavHeaderAndFlush();
        }

        if (traceAudio)
        {
            const auto now = std::chrono::steady_clock::now();
            const double elapsedSinceLast = std::chrono::duration<double>(now - lastTraceTime).count();
            if (forceTracePrint || elapsedSinceLast >= 1.0)
            {
                const double elapsedTotal = std::chrono::duration<double>(now - startTime).count();
                const double totalRms = totalFrames > 0u
                                            ? std::sqrt(sumSquares / (static_cast<double>(totalFrames) * kChannels))
                                            : 0.0;
                const double intRms = intervalFrames > 0u
                                          ? std::sqrt(intervalSumSquares / (static_cast<double>(intervalFrames) * kChannels))
                                          : 0.0;
                std::fprintf(stderr,
                             "[audio-trace]%s t=%.1fs frames=%llu (+%llu) nonZero=%llu (+%llu) "
                             "peak=%d (int=%d) rms=%.1f (%.4f, int=%.1f) played=%llu "
                             "underrun=%llu postUnderrun=%llu overrun=%llu ring=%llu diagDrop=%llu\n",
                             isFinal ? " final" : "",
                             elapsedTotal,
                             static_cast<unsigned long long>(totalFrames),
                             static_cast<unsigned long long>(intervalFrames),
                             static_cast<unsigned long long>(nonZeroFrames),
                             static_cast<unsigned long long>(intervalNonZeroFrames),
                             peakAbs,
                             intervalPeakAbs,
                             totalRms,
                             totalRms / 32768.0,
                             intRms,
                             static_cast<unsigned long long>(playedFrames.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(underrunFrames.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(postAudioUnderrunFrames.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(overrunFrames.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(playbackRing.fillFrames()),
                             static_cast<unsigned long long>(diagDroppedFrames.load(std::memory_order_relaxed)));
                std::fflush(stderr);

                intervalFrames = 0u;
                intervalNonZeroFrames = 0u;
                intervalPeakAbs = 0;
                intervalSumSquares = 0.0;
                lastTraceTime = now;
            }
        }
    }
};

PS2HostAudio::PS2HostAudio()
    : m_impl(std::make_unique<Impl>())
{
}

PS2HostAudio::~PS2HostAudio()
{
    shutdown();
}

void PS2HostAudio::initialize(bool audioDeviceReady)
{
    if (m_impl->initialized.load(std::memory_order_acquire))
        return;

    m_impl->playbackRing.init(kPlaybackRingFrames);
    m_impl->overrunFrames.store(0u, std::memory_order_relaxed);
    m_impl->underrunFrames.store(0u, std::memory_order_relaxed);
    m_impl->postAudioUnderrunFrames.store(0u, std::memory_order_relaxed);
    m_impl->playedFrames.store(0u, std::memory_order_relaxed);
    m_impl->diagDroppedFrames.store(0u, std::memory_order_relaxed);
    m_impl->hasProducedAudio.store(false, std::memory_order_relaxed);

    m_impl->traceAudio = isEnvTruthy("PS2X_TRACE_AUDIO");
    if (const char *dumpEnv = std::getenv("PS2X_DUMP_AUDIO"); dumpEnv != nullptr && dumpEnv[0] != '\0')
    {
        m_impl->dumpPath = dumpEnv;
    }
    else
    {
        m_impl->dumpPath.clear();
    }

    m_impl->startTime = std::chrono::steady_clock::now();
    m_impl->lastTraceTime = m_impl->startTime;
    m_impl->totalFrames = 0u;
    m_impl->nonZeroFrames = 0u;
    m_impl->peakAbs = 0;
    m_impl->sumSquares = 0.0;
    m_impl->intervalFrames = 0u;
    m_impl->intervalNonZeroFrames = 0u;
    m_impl->intervalPeakAbs = 0;
    m_impl->intervalSumSquares = 0.0;

    if (m_impl->traceAudio || !m_impl->dumpPath.empty())
    {
        m_impl->diagRing.init(kDiagRingFrames);
        (void)m_impl->openWavDump();
        m_impl->diagActive.store(true, std::memory_order_release);
    }

#if !defined(PLATFORM_VITA)
    if (audioDeviceReady)
    {
        m_impl->stream = LoadAudioStream(kSampleRate, 16u, kChannels);
        if (IsAudioStreamValid(m_impl->stream))
        {
            m_impl->streamLoaded = true;
            g_activeCallbackTarget.store(m_impl.get(), std::memory_order_release);
            m_impl->streamActive.store(true, std::memory_order_release);
            SetAudioStreamCallback(m_impl->stream, &Impl::raylibCallback);
            PlayAudioStream(m_impl->stream);
            std::fprintf(stderr, "[host-audio] %u Hz stereo 16-bit stream ready (ring=%u frames)\n",
                         kSampleRate, kPlaybackRingFrames);
        }
        else
        {
            std::fprintf(stderr, "[host-audio] warning: LoadAudioStream(%u, 16, %u) failed\n",
                         kSampleRate, kChannels);
        }
    }
    else
    {
        std::fprintf(stderr, "[host-audio] audio device unavailable; host playback disabled\n");
    }
#else
    (void)audioDeviceReady;
#endif

    m_impl->initialized.store(true, std::memory_order_release);
}

void PS2HostAudio::shutdown()
{
    if (!m_impl || !m_impl->initialized.exchange(false, std::memory_order_acq_rel))
        return;

    m_impl->streamActive.store(false, std::memory_order_release);

#if !defined(PLATFORM_VITA)
    if (m_impl->streamLoaded)
    {
        StopAudioStream(m_impl->stream);
        SetAudioStreamCallback(m_impl->stream, nullptr);
        void *expected = m_impl.get();
        (void)g_activeCallbackTarget.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
        UnloadAudioStream(m_impl->stream);
        m_impl->stream = AudioStream{};
        m_impl->streamLoaded = false;
    }
#endif

    m_impl->drainDiagnostics(true, true);
    m_impl->diagActive.store(false, std::memory_order_release);

    if (m_impl->dumpFile)
    {
        std::fclose(m_impl->dumpFile);
        m_impl->dumpFile = nullptr;
    }
}

void PS2HostAudio::pushSamples(const int16_t *stereo, uint32_t frames) noexcept
{
    if (!m_impl || !stereo || frames == 0u)
        return;
    if (!m_impl->initialized.load(std::memory_order_acquire))
        return;

    if (!m_impl->hasProducedAudio.load(std::memory_order_relaxed))
    {
        const uint32_t sampleCount = frames * kChannels;
        for (uint32_t i = 0u; i < sampleCount; ++i)
        {
            if (stereo[i] != 0)
            {
                m_impl->hasProducedAudio.store(true, std::memory_order_relaxed);
                break;
            }
        }
    }

    if (m_impl->streamActive.load(std::memory_order_acquire))
    {
        (void)m_impl->playbackRing.push(stereo, frames, m_impl->overrunFrames);
    }

    if (m_impl->diagActive.load(std::memory_order_acquire))
    {
        (void)m_impl->diagRing.push(stereo, frames, m_impl->diagDroppedFrames);
    }
}

void PS2HostAudio::pollDiagnostics()
{
    if (!m_impl || !m_impl->initialized.load(std::memory_order_acquire))
        return;
    m_impl->drainDiagnostics(false, false);
}

void PS2HostAudio::setMasterVolume(float volume) noexcept
{
    if (!m_impl)
        return;
    m_impl->masterVolume.store(std::clamp(volume, 0.0f, 1.0f), std::memory_order_relaxed);
}

float PS2HostAudio::masterVolume() const noexcept
{
    return m_impl ? m_impl->masterVolume.load(std::memory_order_relaxed) : 1.0f;
}

void PS2HostAudio::setMuted(bool muted) noexcept
{
    if (!m_impl)
        return;
    m_impl->muted.store(muted, std::memory_order_relaxed);
}

bool PS2HostAudio::isMuted() const noexcept
{
    return m_impl ? m_impl->muted.load(std::memory_order_relaxed) : false;
}

void PS2HostAudio::setFocusMuted(bool muted) noexcept
{
    if (!m_impl)
        return;
    m_impl->focusMuted.store(muted, std::memory_order_relaxed);
}
