#pragma once
#include "steamlink/crypto.hpp"
#include <cstdint>
#include <vector>

namespace steamlink {

// Sender side of the reliable control channel (CStreamChannel packets with
// wire type 5/6). The host consumes control messages in strict sequence order:
// it inserts each datagram into a reordering window, confirms everything it
// holds with a cumulative ACK (wire type 7, sequence at offset 7) and asks for
// the missing ids with a NACK (wire type 8, bitmask from offset 19).
//
// A client that never retransmits stalls the channel on the first lost
// datagram: the host keeps waiting for the missing sequence and discards every
// later packet ("Received packet with expected sequence ..., dropped"), which
// is exactly what killed the virtual controller in the middle of a session.
// This window keeps the unacknowledged packets so they can be resent until the
// host confirms them.
class ControlWindow {
public:
    // Capacity must be a power of two: the slots are indexed by the low bits of
    // the sequence.
    explicit ControlWindow(unsigned capacity = 64)
        : capacity_(capacity), slots_(capacity) {}

    void reset(std::uint16_t first_sequence = 0) {
        next_ = first_sequence;
        count_ = 0;
    }

    std::uint16_t next_sequence() const { return next_; }
    unsigned in_flight() const { return count_; }
    unsigned capacity() const { return capacity_; }
    bool full() const { return count_ >= capacity_; }

    // Stores an already built packet under the current next sequence. The
    // caller must build the packet with next_sequence() first.
    void store(const Bytes& packet, std::uint64_t now_us) {
        Slot& slot = slots_[index(next_)];
        slot.sequence = next_;
        slot.packet = packet;
        slot.sent_us = now_us;
        slot.used = true;
        ++next_;
        ++count_;
    }

    // Cumulative ACK: the host received every sequence up to and including
    // `sequence`. Returns how many packets left the window.
    unsigned acknowledge(std::uint16_t sequence) {
        unsigned released = 0;
        while (count_ != 0 && !ahead_of(oldest(), sequence)) {
            Slot& slot = slots_[index(oldest())];
            slot.used = false;
            slot.packet.clear();
            ++released;
            --count_;
        }
        return released;
    }

    // NACK bitmask: a set bit names a missing id, starting at `sequence` and
    // advancing one id per bit (eight per byte).
    unsigned mark_missing(std::uint16_t sequence, const std::uint8_t* mask,
                          std::size_t bytes) {
        unsigned marked = 0;
        if (mask == nullptr) return 0;
        for (std::size_t byte = 0; byte < bytes; ++byte) {
            if (mask[byte] == 0) continue;
            for (unsigned bit = 0; bit < 8; ++bit) {
                if ((mask[byte] & (1u << bit)) == 0) continue;
                const auto id = static_cast<std::uint16_t>(sequence + byte * 8 + bit);
                if (!contains(id)) continue;
                slots_[index(id)].sent_us = 0; // resend on the next tick
                ++marked;
            }
        }
        return marked;
    }

    // Oldest unacknowledged packet, or null when nothing is in flight.
    const Bytes* oldest_packet(std::uint16_t* sequence = nullptr,
                               std::uint64_t* sent_us = nullptr) const {
        if (count_ == 0) return nullptr;
        const Slot& slot = slots_[index(oldest())];
        if (sequence) *sequence = slot.sequence;
        if (sent_us) *sent_us = slot.sent_us;
        return &slot.packet;
    }

    // Records that a stored packet just went out again.
    void mark_sent(std::uint16_t sequence, std::uint64_t now_us) {
        if (!contains(sequence)) return;
        slots_[index(sequence)].sent_us = now_us;
    }

    bool contains(std::uint16_t sequence) const {
        if (count_ == 0) return false;
        return !ahead_of(oldest(), sequence) && ahead_of(next_, sequence);
    }

private:
    struct Slot {
        std::uint16_t sequence = 0;
        Bytes packet;
        std::uint64_t sent_us = 0;
        bool used = false;
    };

    // True when `a` is after `b` in the 16-bit sequence space. The window never
    // spans more than half of the space, so the comparison is unambiguous.
    static bool ahead_of(std::uint16_t a, std::uint16_t b) {
        return static_cast<std::int16_t>(a - b) > 0;
    }

    std::uint16_t oldest() const {
        return static_cast<std::uint16_t>(next_ - count_);
    }

    std::size_t index(std::uint16_t sequence) const {
        return static_cast<std::size_t>(sequence) & (capacity_ - 1);
    }

    unsigned capacity_;
    std::vector<Slot> slots_;
    std::uint16_t next_ = 0;
    unsigned count_ = 0;
};

} // namespace steamlink
