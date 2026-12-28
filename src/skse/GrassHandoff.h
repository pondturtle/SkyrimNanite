#pragma once

#include "ActiveCellMask.h"
#include "viewer/GrassLeaving.h"
#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

namespace snan::skse {
// The game places the grass of a cell on its own schedule, often seconds before or after the objects.
// Our grass stays until the game's exists. No RE objects survive a call.
class GrassHandoff {
  public:
    // complete: every object has loaded. native: how many kinds of grass the game has placed so far.
    struct Cell {
        int x{}, y{};
        bool complete{};
        unsigned native{};
    };
    struct Event {
        int x{}, y{};
        double complete{}, native{}; // seconds after the cell attached, negative when it had not happened
    };
    static constexpr double settleSeconds = 0.1; // the kinds of one cell arrive over a few frames
    static constexpr double maxWaitSeconds = 20.0; // ten seconds and more were seen in a heavy load order

    // Above zero: ours thins out plant by plant over the game's finished grass instead of vanishing in one frame.
    double fadeOutSeconds = 0.;

    void Reset() {
        cells_.clear();
        leaving_.clear();
    }

    // mask comes in with every cell visible. Cells whose grass the game has taken over are removed.
    void Update(double now, std::span<const Cell> attached, double fadeInSeconds, ActiveCellMask& mask) {
        events_.clear();
        leaving_.clear();
        std::erase_if(cells_, [&](const State& s) {
            return std::none_of(attached.begin(), attached.end(), [&](const Cell& c) { return c.x == s.x && c.y == s.y; });
        });
        // A later cell can be the first evidence of native grass on this frame.
        // Decide whether to wait for bare cells before committing any handoffs.
        if (!seen_)
            seen_ = std::any_of(attached.begin(), attached.end(), [](const Cell& c) { return c.native != 0; });
        for (const auto& c : attached) {
            auto it = std::find_if(cells_.begin(), cells_.end(), [&](const State& s) { return c.x == s.x && c.y == s.y; });
            if (it == cells_.end()) it = cells_.insert(cells_.end(), State{c.x, c.y, now});
            auto& s = *it;
            if (c.complete && s.complete < 0.) s.complete = now;
            if (c.native != s.count) {
                s.count = c.native;
                s.changed = now;
            }
            // Once the game has taken over, a later change of its grass never brings ours back.
            if (!s.done) {
                const bool grown = s.count && now - s.changed >= settleSeconds + fadeInSeconds;
                // Bare ground, or grass switched off. Without any sign of native grass follow the objects.
                const bool bare = s.complete >= 0. && !s.count && (!seen_ || now - s.complete >= maxWaitSeconds);
                s.done = grown || bare;
                if (s.done) s.start = now;
                if (s.done) events_.push_back({s.x, s.y, s.complete < 0. ? -1. : s.complete - s.attached, s.count ? s.changed - s.attached : -1.});
            }
            if (!s.done) continue;
            const double u = fadeOutSeconds > 0. ? (now - s.start) / fadeOutSeconds : 1.;
            const int cell = ActiveCellMask::BitIndex(s.x, s.y);
            if (u < 1. && cell >= 0 && leaving_.size() < viewer::kMaxGrassLeaving)
                leaving_.push_back({static_cast<std::uint32_t>(cell), static_cast<float>(1. - u * u * (3. - 2. * u))});
            else
                mask.Exclude(s.x, s.y);
        }
    }
    std::span<const Event> Events() const { return events_; }
    // Still visible in the mask, with the share of plants that is left.
    std::span<const viewer::GrassLeaving> Leaving() const { return leaving_; }

  private:
    struct State {
        int x{}, y{};
        double attached{}, complete{-1.}, changed{}, start{};
        unsigned count{};
        bool done{};
    };
    std::vector<State> cells_;
    std::vector<Event> events_;
    std::vector<viewer::GrassLeaving> leaving_;
    bool seen_{};
};
} // namespace snan::skse
