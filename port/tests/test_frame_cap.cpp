// The scripts' temporary frame limit above 30 FPS (tlg_frame_cap.h): credits, the falling bridge
// and the pit bridge, and the markers the Lua shim turns into them.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "tlg_frame_cap.h"
#include "tlg_graphics.h"
#include "tlg_settings.h"

#ifndef _WIN32
static int _putenv_s(const char* name, const char* value) { return setenv(name, value, 1); }
#endif

extern "C" void tlg_lua_status(uintptr_t loadbuffer);
extern "C" __attribute__((sysv_abi)) int tlg_lua_load(void* L, void* options, const char* buffer,
                                                      uint64_t size, const char* name);

namespace {

std::string loaded;  // the chunk the game would have loaded

__attribute__((sysv_abi)) int FakeLoad(void*, void*, const char* buffer, uint64_t size,
                                       const char*) {
    loaded.assign(buffer, size);
    return 0;
}

std::string Load(const std::string& chunk, const char* name = "chunk") {
    loaded.clear();
    tlg_lua_load(nullptr, nullptr, chunk.data(), chunk.size(), name);
    return loaded;
}

std::size_t Count(const std::string& text, const char* needle) {
    std::size_t n = 0;
    for (std::size_t at = text.find(needle); at != std::string::npos;
         at = text.find(needle, at + 1)) {
        ++n;
    }
    return n;
}

const char* Falling = "data_trico/game/scripts/stages/s06_FallingBridge/missionScript.lua";
const char* Pit = "data_trico/game/scripts/stages/s10_Pit/missionScript.lua";
const char* Common = "data_trico/game/scripts/common/MissionScript.lua";
const char* FallingChunk =
    "MS.SetGameSpeed(0.15, 0.25)\n"
    "MS.SetGameSpeed_Tbl('C_fb_040_001')\n"
    "MS.SetGameSpeed(1, 1)\n";
const char* PitChunk = "MS.SetGameSpeed(0.85, 0.1)\nMS.SetGameSpeed(0.10, 0.2)\n";

void States() {
    TlgFrameCap::State s;
    assert(s.Limit(30) == 0);
    s.Mission("s18_Ending _030_Ending_StaffRoll");
    assert(s.Limit(30) == 30 && s.Limit(60) == 60 && s.Limit(0) == 0);
    s.Mission("_Worker something");           // helper scenes change nothing
    s.Mission("s18_Ending sub_credits");
    assert(s.Limit(30) == 30);
    s.Mission("s18_Ending _050_Ending_TimeLapse");
    assert(s.Limit(30) == 0);

    s.Mission("s06_FallingBridge FB_e02_Demo_003");
    s.Speed(true);
    assert(s.Limit(0) == 30);
    s.Mission("s06_FallingBridge FB_f01_GoalTerrace_001");  // the slow motion spans scenes
    assert(s.Limit(0) == 30);
    s.Speed(false);
    assert(s.Limit(0) == 0);
    s.Speed(true);
    s.Mission("s07_Alone AL_a01_Start");  // left the bridge without the end of the slow motion
    assert(s.Limit(0) == 0);

    s.Mission("s10_Pit s10_04_In_the_Bridge_001");
    s.Speed(true);
    s.Cutscene("game/stages/s10_Pit/demo/pi_160_p04_A action_1");
    assert(s.Limit(0) == 30);
    s.Cutscene("game/stages/s10_Pit/demo/pi_160_trico finish");
    assert(s.Limit(0) == 30);
    s.Cutscene("game/stages/s10_Pit/demo/pi_160_p04_A force_finish");
    assert(s.Limit(0) == 0);

    using TlgGraphics::CappedLimit;
    assert(CappedLimit(0, 30, 60) == 30 && CappedLimit(60, 30, 60) == 30);
    assert(CappedLimit(120, 60, 240) == 60 && CappedLimit(30, 60, 240) == 30);  // never raises
    assert(CappedLimit(0, 0, 240) == 0 && CappedLimit(0, 30, 30) == 0);
}

void Scripts() {
    tlg_lua_status(reinterpret_cast<uintptr_t>(&FakeLoad));
    auto& v = TlgSettings::Get();
    v.bridge_fix = false;

    // 30 FPS: the bridge scripts stay as the game ships them.
    v.applied_engine_fps = 30;
    assert(Load(FallingChunk, Falling) == FallingChunk);
    assert(Load(PitChunk, Pit) == PitChunk);
    // The collapsing bridge fix (opt-in) works at any rate.
    v.bridge_fix = true;
    assert(Load(PitChunk, Pit).find("--MS.SetGameSpeed(0.10, 0.2)") != std::string::npos);
    v.bridge_fix = false;

    // Above 30 FPS: every call of the falling bridge reports, only the start of the pit's.
    v.applied_engine_fps = 60;
    const std::string falling = Load(FallingChunk, Falling);
    assert(Count(falling, "_TLGSGS(0.15, 0.25)") == 1 && Count(falling, "_TLGSGS(1, 1)") == 1);
    assert(falling.find("MS.SetGameSpeed_Tbl('C_fb_040_001')") != std::string::npos);
    assert(falling.find("local function _TLGSGS") == 0);
    const std::string pit = Load(PitChunk, Pit);
    assert(Count(pit, "_TLGSGS(0.10, 0.2)") == 1 && pit.find("MS.SetGameSpeed(0.85, 0.1)") != std::string::npos);

    // The scene markers go into the two functions of common/MissionScript.lua.
    const std::string common =
        "function MS_DemoRoot_NextState(ext, act, id, sender, param)\nend\n"
        "function MSCore_L_CallState(func, stage, state, et)\nend\n";
    const std::string marked = Load(common, Common);
    assert(marked.find("--TLGDEMO ") != std::string::npos && marked.find("--TLGMISSION ") != std::string::npos);

    // Markers become the limit; the game gets an empty chunk.
    v.credits_fps = 30;
    assert(Load("--TLGMISSION s18_Ending _030_Ending_StaffRoll") == "--");
    assert(v.script_fps_cap == 30u);
    Load("--TLGMISSION s19_FlashBack scene");
    assert(v.script_fps_cap == 0u);
    Load("--TLGSPEED 1");
    assert(v.script_fps_cap == 30u);
    Load("--TLGSPEED 0");
    assert(v.script_fps_cap == 0u);

    // The setting: tlg.ini and the environment.
    const char* path = "frame-cap-test.ini";
    _putenv_s("TLG_CONFIG", path);
    _putenv_s("TLG_CREDITS_FPS", "unlocked");
    TlgSettings::Load();
    assert(v.credits_fps == 0);
    _putenv_s("TLG_CREDITS_FPS", "60");
    TlgSettings::Load();
    assert(v.credits_fps == 60);
    TlgSettings::Save();
    std::remove(path);
}

}  // namespace

int main() {
    States();
    Scripts();
    std::printf("frame-cap-test ok\n");
    return 0;
}
