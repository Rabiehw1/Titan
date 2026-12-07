#pragma once

#include <vector>
#include <ymir/core/types.hpp>

#include <ymir/util/event.hpp>

#include <SDL3/SDL_audio.h>

#include <array>
#include <atomic>
#include <span>

namespace app {

struct Sample {
    sint16 left, right;
};

class AudioSystem {
public:
    bool Init(int sampleRate, SDL_AudioFormat format, int channels, uint32 bufferSize);
    void Deinit();

    bool Start();
    bool Stop();
    bool IsRunning() const;

    bool GetAudioStreamFormat(int *sampleRate, SDL_AudioFormat *format, int *channels);

    void ReceiveSample(sint16 left, sint16 right);

    /// @brief Starts collecting the samples of one frame instead of playing them. Used while rewinding.
    void BeginReversedFrame() {
        m_reverseChunk.clear();
        m_collectReversed = true;
    }

    /// @brief Plays the samples collected since BeginReversedFrame() backwards.
    ///
    /// Rewinding loads the state before each earlier frame and runs that frame forward, so playing each frame's
    /// audio as produced repeats short forward snippets that jump at every frame (the stutter). Played backwards,
    /// consecutive rewound frames join seamlessly into the game's audio running in reverse.
    void EndReversedFrame() {
        m_collectReversed = false;
        for (auto it = m_reverseChunk.rbegin(); it != m_reverseChunk.rend(); ++it) {
            PushSample(it->left, it->right);
        }
        m_reverseChunk.clear();
    }

    void Snapshot(std::span<Sample, 2048> out) const {
        const uint32 readPos = m_readPos.load(std::memory_order_relaxed);
        std::copy(m_buffer.begin() + readPos, m_buffer.end(), out.begin());
        std::copy(m_buffer.begin(), m_buffer.begin() + readPos, out.begin() + out.size() - readPos);
    }

    void SetGain(float gain) {
        m_gain = gain;
        UpdateGain();
    }

    float GetGain() const {
        return m_gain;
    }

    void SetMute(bool mute) {
        m_mute = mute;
        UpdateGain();
    }

    bool IsMute() const {
        return m_mute;
    }

    void SetSync(bool sync) {
        m_sync = sync;
        if (!sync) {
            m_bufferNotFullEvent.Set();
        }
    }

    bool IsSync() const {
        return m_sync;
    }

    void SetSilent(bool silent) {
        m_silent = silent;
        if (silent) {
            m_bufferNotFullEvent.Set();
        }
    }

    bool IsSilent() const {
        return m_silent;
    }

    uint32 GetBufferCount() const {
        const uint32 readPos = m_readPos.load(std::memory_order_relaxed);
        const uint32 writePos = m_writePos.load(std::memory_order_relaxed);
        return (writePos >= readPos) ? (writePos - readPos) : (m_buffer.size() - (readPos - writePos));
    }

    uint32 GetBufferCapacity() const {
        return m_buffer.size();
    }

private:
    SDL_AudioStream *m_audioStream = nullptr;
    bool m_running = false;

    std::array<Sample, 2048> m_buffer{};
    std::atomic_uint32_t m_readPos = 0;
    std::atomic_uint32_t m_writePos = 0;
    util::Event m_bufferNotFullEvent{true};

    std::atomic_bool m_sync = true;
    std::atomic_bool m_silent = false;

    float m_gain = 0.8f;
    bool m_mute = false;

    void UpdateGain();

    void PushSample(sint16 left, sint16 right);

    // Samples of the frame being rewound; only touched by the emulator thread
    bool m_collectReversed = false;
    std::vector<Sample> m_reverseChunk;

    void ProcessAudioCallback(SDL_AudioStream *stream, int additional_amount, int total_amount);
};

} // namespace app
