#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace steamlink {
// Bounded S16 stereo FIFO between the media thread (producer) and the audio
// output thread (consumer): one producer, one consumer, no locks. The producer
// drops the oldest frames on overrun so audio stays live; the consumer reports
// underflow whenever a full output block cannot be filled (the caller then
// emits silence so the device clock keeps running).
//
// Input frames are converted to 48 kHz stereo: mono is duplicated, extra
// channels keep the first two, and a host rate other than 48 kHz is resampled
// with a Q16 phase accumulator (duplicate/drop, no filtering).
class AudioFifo {
public:
    static constexpr unsigned default_frames = 4096; // ~85 ms at 48 kHz
    explicit AudioFifo(unsigned frames = default_frames) { reset_capacity(frames); }

    unsigned capacity() const { return capacity_; }
    unsigned available() const {
        return (write_ - read_) & (capacity_ - 1);
    }
    unsigned milliseconds() const {
        return unsigned(std::uint64_t(available()) * 1000ull / 48000ull);
    }
    std::uint64_t overruns() const { return overruns_; }
    std::uint64_t underflows() const { return underflows_; }
    void count_underflow() { ++underflows_; }

    void reset() {
        read_ = 0;
        write_ = 0;
        phase_ = 0;
    }

    // Appends interleaved S16 frames. Returns the number of 48 kHz stereo
    // frames appended (0 when the input holds no complete frame).
    unsigned push(const std::uint8_t* data, std::size_t bytes, unsigned channels, unsigned rate) {
        if (!data || !bytes || !channels || !capacity_) return 0;
        const std::size_t frame_bytes = std::size_t(channels) * 2;
        const std::size_t input_frames = bytes / frame_bytes;
        if (!input_frames) return 0;
        const std::uint32_t step = std::uint32_t((std::uint64_t(48000) << 16) /
            (rate ? rate : 48000));
        unsigned write = write_;
        unsigned read = read_;
        const unsigned buffered = (write - read) & (capacity_ - 1);
        // Upper bound of frames this call can emit: ceil(input * step / 65536).
        const unsigned emitted_max = unsigned((std::uint64_t(input_frames) * step + 65535) >> 16);
        if (buffered + emitted_max > capacity_ - 1) {
            const unsigned excess = buffered + emitted_max - (capacity_ - 1);
            read = (read + excess) & (capacity_ - 1);
            read_ = read; // drop the oldest frames: live audio wins
            overruns_ += excess;
        }
        const auto sample_at = [&](std::size_t frame, unsigned channel) {
            const auto index = frame * frame_bytes + std::size_t(channel) * 2;
            return static_cast<std::int16_t>(static_cast<std::uint16_t>(data[index]) |
                (static_cast<std::uint16_t>(data[index + 1]) << 8));
        };
        unsigned appended = 0;
        for (std::size_t i = 0; i < input_frames; ++i) {
            phase_ += step;
            while (phase_ >= 65536u) {
                phase_ -= 65536u;
                const auto left = sample_at(i, 0);
                const auto right = channels == 1 ? left : sample_at(i, 1);
                const auto index = std::size_t(write) * 2;
                samples_[index] = left;
                samples_[index + 1] = right;
                write = (write + 1) & (capacity_ - 1);
                ++appended;
            }
        }
        write_ = write;
        return appended;
    }

    // Copies one block of stereo frames; false when fewer than `frames` are
    // buffered (the caller emits silence and counts the underflow).
    bool pop(std::int16_t* block, unsigned frames) {
        if (!block || !frames || !capacity_) return false;
        const unsigned write = write_;
        const unsigned read = read_;
        if (((write - read) & (capacity_ - 1)) < frames) return false;
        for (unsigned i = 0; i < frames; ++i) {
            const auto index = std::size_t((read + i) & (capacity_ - 1)) * 2;
            block[i * 2] = samples_[index];
            block[i * 2 + 1] = samples_[index + 1];
        }
        read_ = (read + frames) & (capacity_ - 1);
        return true;
    }

    // Drops the oldest frames until `target_frames` remain and returns how many
    // were dropped. Only the consumer (the thread that owns the read cursor)
    // may call this: it keeps the pipeline close to live when the host delivers
    // a burst. The first PCM packet of a Steam session carried ~98 ms at once,
    // which would otherwise stay buffered for the whole session and leave the
    // sound ~60 ms behind the picture.
    unsigned trim(unsigned target_frames) {
        if (!capacity_) return 0;
        const unsigned write = write_;
        const unsigned read = read_;
        const unsigned buffered = (write - read) & (capacity_ - 1);
        if (buffered <= target_frames) return 0;
        const unsigned dropped = buffered - target_frames;
        read_ = (read + dropped) & (capacity_ - 1);
        return dropped;
    }

private:
    void reset_capacity(unsigned frames) {
        unsigned capacity = 64;
        while (capacity < frames) capacity <<= 1;
        capacity_ = capacity;
        samples_.assign(std::size_t(capacity_) * 2, 0);
        reset();
    }
    unsigned capacity_ = 0;
    std::vector<std::int16_t> samples_;
    volatile unsigned read_ = 0;
    volatile unsigned write_ = 0;
    std::uint32_t phase_ = 0;
    std::uint64_t overruns_ = 0;
    std::uint64_t underflows_ = 0;
};
} // namespace steamlink
