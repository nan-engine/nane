#pragma once

#include <utility>

namespace nane {

// The standalone player normally starts in relative mode. A cursor screen
// can defer that initial request or temporarily borrow an existing capture.
class GameMouseCapture final {
public:
    explicit GameMouseCapture(bool automatic = false) noexcept
        : automatic_(automatic), pending_(automatic) {}

    void focus_lost() noexcept { pending_ = false; }

    [[nodiscard]] bool target(bool captured, bool wants_cursor, bool restart_pending) noexcept {
        if (wants_cursor) {
            if (captured) pending_ = automatic_;
            return false;
        }
        // New Game may close the menu several frames before the new session starts.
        // Consume the request once, even if the window can no longer take focus.
        if (!restart_pending && std::exchange(pending_, false)) return true;
        return captured;
    }

private:
    bool automatic_;
    bool pending_;
};

} // namespace nane
