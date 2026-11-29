#pragma once

#include <cstdint>

namespace steamlink {

enum class ConnectStage { steam, media, picture, playing };

class ConnectDeadline {
public:
    void reset(std::uint64_t now, ConnectStage stage = ConnectStage::steam) {
        stage_ = stage;
        since_ = now;
    }

    void advance(ConnectStage stage, std::uint64_t now) {
        if (stage > stage_) reset(now, stage);
    }

    ConnectStage stage() const { return stage_; }

    const char* failure(std::uint64_t now) const {
        const auto elapsed = now >= since_ ? now - since_ : 0;
        switch (stage_) {
        case ConnectStage::steam:
            if (elapsed >= 20000000) return "Steam did not answer. Check that Steam is open and Remote Play is enabled.";
            break;
        case ConnectStage::media:
            if (elapsed >= 12000000) return "Steam accepted the stream, but the media connection could not open.";
            break;
        case ConnectStage::picture:
            if (elapsed >= 15000000) return "The media connection opened, but no picture arrived.";
            break;
        case ConnectStage::playing:
            break;
        }
        return nullptr;
    }

private:
    ConnectStage stage_ = ConnectStage::steam;
    std::uint64_t since_ = 0;
};

} // namespace steamlink
