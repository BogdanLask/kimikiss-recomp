#pragma once

#include <cstdint>
#include <memory>

// [kimikiss-recomp] Streams 48 kHz interleaved 16-bit stereo PCM from IopSpu2
// to a host audio device via a lock-free bounded SPSC ring buffer, with opt-in
// WAV capture (PS2X_DUMP_AUDIO), live statistics (PS2X_TRACE_AUDIO), and host
// master volume / focus-mute controls.
class PS2HostAudio
{
public:
    static constexpr uint32_t kSampleRate = 48000u;
    static constexpr uint32_t kChannels = 2u;

    PS2HostAudio();
    ~PS2HostAudio();

    PS2HostAudio(const PS2HostAudio &) = delete;
    PS2HostAudio &operator=(const PS2HostAudio &) = delete;

    void initialize(bool audioDeviceReady);
    void shutdown();

    // Producer side (called from EE/IOP thread via IopHost::audioSamples).
    // Never blocks on host audio I/O or diagnostic file writes.
    void pushSamples(const int16_t *stereo, uint32_t frames) noexcept;

    // Consumer/diagnostic side (called periodically from the host main loop).
    void pollDiagnostics();

    // [kimikiss-recomp] Lock-free host playback gain & mute controls (do not affect WAV diagnostics).
    void setMasterVolume(float volume) noexcept;
    [[nodiscard]] float masterVolume() const noexcept;
    void setMuted(bool muted) noexcept;
    [[nodiscard]] bool isMuted() const noexcept;
    void setFocusMuted(bool muted) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
