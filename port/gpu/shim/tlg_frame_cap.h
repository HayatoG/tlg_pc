// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <string_view>

/// tlg: the temporary frame limit the game's scripts ask for above 30 FPS (tlg_lua.cpp feeds it,
/// the present thread applies it). Two cases, both from tabnul/the-last-guardian-definitive:
/// - the end credits hitch at every cut above the PS4's 30 FPS (setting credits_fps);
/// - the slow motions of the falling bridge (s06 tail catch) and of the pit bridge (s10) only
///   work at 30 FPS: above it the catch can be missed and the game waits forever.
namespace TlgFrameCap {

struct State {
    bool slow_motion = false; ///< a slow motion that needs 30 FPS is running
    bool credits = false;     ///< the current mission scene is the staff roll

    /// The frame limit now, 0 = none. `credits_fps` is the setting: 30, 60 or 0 (no limit).
    [[nodiscard]] std::uint32_t Limit(int credits_fps) const {
        if (credits && credits_fps > 0) {
            return static_cast<std::uint32_t>(credits_fps);
        }
        return slow_motion ? 30u : 0u;
    }

    /// A wrapped MS.SetGameSpeed call: below 1 starts the slow motion, 1 or more ends it.
    void Speed(bool slowed) {
        slow_motion = slowed;
    }

    /// A cutscene changed state: `text` is "<cutscene file> <state>". The pit bridge keeps its
    /// cap past the speed reset until its cutscene ends: back at the full rate right at the
    /// reset, the game crashed at Trico's catch in tabnul's tests.
    void Cutscene(std::string_view text) {
        if (text.starts_with("game/stages/s10_Pit/demo/pi_160_p04_A ") &&
            text.find("finish") != std::string_view::npos) {
            slow_motion = false;
        }
    }

    /// The game entered a mission scene: `text` is "<stage> <scene>". Helper scenes ("_Worker",
    /// "sub_...") come all the time and change nothing. Leaving the two bridge stages ends a
    /// slow motion whose end never came (a death or a stage jump).
    void Mission(std::string_view text) {
        const std::size_t space = text.find(' ');
        if (text.starts_with("_") || space == std::string_view::npos ||
            text.substr(space + 1).starts_with("sub_")) {
            return;
        }
        const std::string_view stage = text.substr(0, space);
        credits = stage == "s18_Ending" &&
                  text.find("_Ending_StaffRoll") != std::string_view::npos;
        if (stage != "s06_FallingBridge" && stage != "s10_Pit") {
            slow_motion = false;
        }
    }
};

} // namespace TlgFrameCap
