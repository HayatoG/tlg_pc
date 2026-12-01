// The button hints edit (tlg_lua.cpp): with hide_button_hints the game's hint boxes (the frame
// with the button to press) are never shown, while the guide objects and their tutorial logic
// run on. The setting comes from tlg.ini or TLG_HIDE_BUTTON_HINTS.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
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

// The two places of game/scripts/guide/guidesystem.lua the edit looks for, with the game's own
// commented-out copy of the call in between.
const char* GuideSystemChunk =
    "GuideSystem = {\n"
    "\tSetupData = function( self, data, sysData )\n"
    "\t\tif data.Condition.ViewCond ~= nil then sysData.isCallViewCond = true end\n"
    "\tend,\n"
    "\tcheckDisp = function( id , deltaTime )\n"
    "\t\tlocal sys = GuideSystem.data_list[id]\n"
    "\t\t--if sys.Condition.ViewCond(\n"
    "\t\treturn sys.Condition.ViewCond(sys.Condition\n"
    "\t\t\t\t,deltaTime\n"
    "\t\t\t\t,sys.sysParam.chkTbl )\n"
    "\tend,\n"
    "}\n";

// A guide system of another build: one anchor is missing.
const char* HalfChunk =
    "if data.Condition.ViewCond ~= nil then sysData.isCallViewCond = true end\n";

std::string Load(const char* chunk, const char* name) {
    loaded.clear();
    tlg_lua_load(nullptr, nullptr, chunk, std::strlen(chunk), name);
    return loaded;
}

}  // namespace

int main() {
    tlg_lua_status(reinterpret_cast<uintptr_t>(&FakeLoad));
    auto& v = TlgSettings::Get();
    const char* guide_name = "data_trico/game/scripts/guide/GuideSystem.lua";

    // Off: the chunk reaches the game untouched.
    v.hide_button_hints = false;
    assert(Load(GuideSystemChunk, guide_name) == GuideSystemChunk);

    // On: every hint asks checkDisp, which says no before the game's own condition.
    v.hide_button_hints = true;
    const std::string guide = Load(GuideSystemChunk, guide_name);
    assert(guide.find("\t\tsysData.isCallViewCond = true\n") != std::string::npos);
    assert(guide.find("if data.Condition.ViewCond ~= nil") == std::string::npos);
    assert(guide.find("do return false end return sys.Condition.ViewCond(sys.Condition") !=
           std::string::npos);
    assert(guide.find("--if sys.Condition.ViewCond(\n") != std::string::npos);  // untouched
    // The loader's names differ in case between the archives.
    assert(Load(GuideSystemChunk, "data_trico/game/scripts/guide/guidesystem.lua") == guide);

    // Another file with the same text, or a guide system missing an anchor, is left alone.
    assert(Load(GuideSystemChunk, "data_trico/game/scripts/other.lua") == GuideSystemChunk);
    assert(Load(HalfChunk, guide_name) == HalfChunk);

    // tlg.ini and the environment carry the option.
    const char* path = "lua-guide-test.ini";
    {
        std::ofstream out(path);
        out << "hide_button_hints=1\n";
    }
    _putenv_s("TLG_CONFIG", path);
    _putenv_s("TLG_HIDE_BUTTON_HINTS", "");
    TlgSettings::Load();
    assert(v.hide_button_hints);
    _putenv_s("TLG_HIDE_BUTTON_HINTS", "0");
    TlgSettings::Load();
    assert(!v.hide_button_hints);

    // Save keeps it in the file (the in-game menu writes the same keys).
    v.hide_button_hints = true;
    TlgSettings::Save();
    {
        std::ifstream in(path);
        std::stringstream text;
        text << in.rdbuf();
        assert(text.str().find("hide_button_hints=1\n") != std::string::npos);
    }
    std::remove(path);
    std::printf("lua-guide-test ok\n");
    return 0;
}
