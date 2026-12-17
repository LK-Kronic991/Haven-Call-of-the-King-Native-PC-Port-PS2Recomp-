// haven-local: exact-spot saves. Loading a save puts Haven back where he was when it was written.
//
// The game's 80-byte save only holds the name of a start point, so loading always restarts the area. In memory the
// game also keeps what it needs to put Haven back after a death: position, facing, item counts and 12 bytes of
// progress flags per level. This stores that next to the save and hands it back while the save is being loaded:
//   save file closed after writing -> <saves>/exact_spots/slotNN.bin (tagged with the 80 save bytes it belongs to)
//   save file closed after reading -> remember the spot if those 80 bytes are the same
//   RestartGame(start point)       -> LevConSetName loads the saved level instead, with its start position set to the
//                                     spot; afterwards the game's own last checkpoint is put back, so dying behaves
//                                     as it did before the save.
// In a cutscene the last checkpoint is stored instead; in a vehicle or flying nothing is (the save loads normally).
// RestartGame then starts the music that belongs to the start point; havenEsMusicHook swaps in the tune that was playing
// when the save was written (spot files from before that was stored: the tune the level itself asked for).
// Off by default since 2026-12-17 (the game's own save system only); PS2X_EXACT_SAVE=1 turns it on.
#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

extern void (*g_havenSaveFileClosed)(uint8_t *rdram, const std::filesystem::path &file, bool written); // MemoryCard.cpp

namespace
{
    constexpr uint32_t kEsLevels = 0x58C868u, kEsLevelStride = 0x15Cu, kEsLevelCount = 0x597670u;
    constexpr uint32_t kEsCurLevel = 0x58947Cu;                       // record of the level Haven is in
    constexpr uint32_t kEsCkptPos = 0x51FA08u, kEsCkptAngle = 0x51FA14u;
    constexpr uint32_t kEsItems = 0x526B68u, kEsItemsCkpt = 0x526B88u; // 7 words each
    constexpr uint32_t kEsPlayer = 0x526CC0u;                         // +0 position, +0xA6 facing, +0xE4 bit 2 = no control
    constexpr uint32_t kEsVehicles = 0x51CE10u, kEsVehicleStride = 0x50u;
    constexpr uint32_t kEsSaveStartName = 0x571EDDu;                  // start point name inside the save block
    constexpr uint32_t kEsMaxLevels = 128u;

    struct HavenExactSpot
    {
        char magic[8];
        uint8_t save[80];
        char level[32];
        uint32_t levelCount;
        float pos[3];
        int32_t angle;
        float ckptPos[3];
        int32_t ckptAngle;
        uint32_t items[7];
        uint32_t itemsCkpt[7];
        uint32_t flags[kEsMaxLevels][3];
        uint32_t flagsCkpt[kEsMaxLevels][3];
        int32_t music; // music id (kEsSounds +0xC), -1 = silence, kEsMusicUnknown = not in the file
    };
    constexpr int32_t kEsMusicUnknown = -2;
    constexpr size_t kEsSizeWithoutMusic = offsetof(HavenExactSpot, music); // first version of the file
    constexpr uint32_t kEsMusicIndex = 0x571EC4u;                           // sound table index of the current music
    constexpr uint32_t kEsSounds = 0x51FAB0u, kEsSoundStride = 0x10u;       // +0xC id
    constexpr uint32_t kEsStarts = 0x51A418u, kEsStartStride = 0x18u;       // start points: +0 name, +4 level, +0xC music id / 2
    constexpr char kEsMagic[8] = {'H', 'V', 'N', 'S', 'P', 'O', 'T', '1'};

    HavenExactSpot s_esSpot{};
    bool s_esPending = false;  // s_esSpot belongs to the save that was just read
    bool s_esLoading = false;  // inside RestartGame for that save
    uint32_t s_esRecord = 0u;  // level record whose start position is borrowed
    uint8_t s_esStartPos[16];
    bool s_esMusicDue = false;                 // the level is in place, RestartGame picks the music next
    int32_t s_esLevelMusic = kEsMusicUnknown;  // tune the level asked for while it was being loaded
    uint32_t s_esPlaceUntil = 0u;              // game frame until which the level's start script may not move Haven
    uint32_t s_esPlaceLevel = 0u;              // level record he was put back in
    constexpr uint32_t kEsFrameCounter = 0x6361ACu;
    uint32_t s_esWatchUntil = 0u;  // after a load: until this game frame, undo a level entrance that moved Haven
    uint32_t s_esWatchStart = 0u;
    bool s_esWatchSawIntro = false; // the level took control away (entrance / intro) since the load
    uint32_t s_esWatchControlFrames = 0u; // frames in a row with control back after that
    // Arena (newarena, levarena.elf): the arena's state lives in the level module and starts at round 0 on every load;
    // its level flags (+0x140) only record progress: 4 = all three rounds won, 8 = took the lift down afterwards.
    constexpr uint32_t kEsArenaState = 0x2097508u; // levarena.elf: pointer to the arena state (+0x14 round, 4 = won)
    uint32_t s_esArenaUntil = 0u;                  // game frame until which a "rounds already won" restore may happen
    // Game frame at which the current level last changed (or was taken over by the level boxes). Saves made soon after
    // keep no exact spot: the game autosaves while a lift is still carrying Haven into the new level (shaft -> caves),
    // and that spot is in mid-ride, with no lift under it on a load. The save's own start point is right there.
    uint32_t s_esLevelSince = 0u;
    constexpr uint32_t kEsNewLevelFrames = 1200u; // ~20 s

    inline uint8_t *havenEsPtr(uint8_t *rdram, uint32_t a) { return rdram + (a & 0x03FFFFFFu); }
    inline uint32_t havenEsU32(uint8_t *rdram, uint32_t a)
    {
        uint32_t v;
        std::memcpy(&v, havenEsPtr(rdram, a), 4);
        return v;
    }

    std::string havenEsLevelName(uint8_t *rdram, uint32_t record)
    {
        const uint32_t p = record ? havenEsU32(rdram, record + 0x14u) : 0u;
        if (p < 0x100000u || p >= 0x2000000u)
            return {};
        const char *s = reinterpret_cast<const char *>(havenEsPtr(rdram, p));
        return std::string(s, strnlen(s, 31));
    }

    int32_t havenEsMusicId(uint8_t *rdram, int32_t index)
    {
        return (index < 0 || index >= 4096) ? -1 : static_cast<int32_t>(havenEsU32(rdram, kEsSounds + static_cast<uint32_t>(index) * kEsSoundStride + 0xCu));
    }

    // trnspInt is only the set of a cutscene (the transport ride out of the refinery). The game autosaves during it with
    // the Nequam flight as start point; Haven's place there means nothing, and the level is empty without the cutscene.
    bool havenEsCutsceneLevel(const char *level) { return std::strcmp(level, "trnspInt") == 0; }

    // Returns why there is no usable spot, or nullptr when s is filled in.
    const char *havenEsCapture(uint8_t *rdram, HavenExactSpot &s)
    {
        const uint32_t record = havenEsU32(rdram, kEsCurLevel);
        const std::string name = havenEsLevelName(rdram, record);
        s.levelCount = havenEsU32(rdram, kEsLevelCount);
        if (name.empty() || s.levelCount == 0u || s.levelCount > kEsMaxLevels)
            return "no level is active";
        if (record < kEsLevels || (record - kEsLevels) % kEsLevelStride != 0u ||
            (record - kEsLevels) / kEsLevelStride >= s.levelCount)
            return "unknown level";
        for (const char *flying : {"Orbit", "Atmos", "CraftBattles", "flight", "volcspd", "attract", "dethStar"})
            if (name.find(flying) != std::string::npos)
                return "flying level";
        if (havenEsCutsceneLevel(name.c_str()))
            return "cutscene level";
        if (s_esLevelSince != 0u && havenEsU32(rdram, kEsFrameCounter) - s_esLevelSince < kEsNewLevelFrames)
            return "the level has only just started (the game's own start point is used)";
        for (uint32_t v = kEsVehicles, n = 0; havenEsU32(rdram, v + 4u) != 0u && n < 64u; v += kEsVehicleStride, ++n)
            if (havenEsU32(rdram, v + 0x44u) != 0u && (havenEsU32(rdram, v + 0x48u) & 1u))
                return "in a vehicle";

        std::memcpy(s.level, name.c_str(), name.size() + 1u);
        s.music = havenEsMusicId(rdram, static_cast<int32_t>(havenEsU32(rdram, kEsMusicIndex)));
        std::memcpy(s.ckptPos, havenEsPtr(rdram, kEsCkptPos), 12);
        std::memcpy(&s.ckptAngle, havenEsPtr(rdram, kEsCkptAngle), 4);
        std::memcpy(s.itemsCkpt, havenEsPtr(rdram, kEsItemsCkpt), sizeof(s.itemsCkpt));
        for (uint32_t i = 0; i < s.levelCount; ++i)
        {
            std::memcpy(s.flags[i], havenEsPtr(rdram, kEsLevels + i * kEsLevelStride + 0x140u), 12);
            std::memcpy(s.flagsCkpt[i], havenEsPtr(rdram, kEsLevels + i * kEsLevelStride + 0x14Cu), 12);
        }
        std::memcpy(s.items, havenEsPtr(rdram, kEsItems), sizeof(s.items));
        std::memcpy(s.pos, havenEsPtr(rdram, kEsPlayer), 12);
        int16_t facing;
        std::memcpy(&facing, havenEsPtr(rdram, kEsPlayer + 0xA6u), 2);
        s.angle = facing;
        if (havenEsU32(rdram, kEsPlayer + 0xE4u) & 4u) // cutscene: the last checkpoint is the safe place
        {
            std::memcpy(s.pos, s.ckptPos, 12);
            s.angle = s.ckptAngle;
            std::memcpy(s.items, s.itemsCkpt, sizeof(s.items));
            std::memcpy(s.flags, s.flagsCkpt, sizeof(s.flags));
        }
        for (float f : s.pos)
            if (!(f > -100000.0f && f < 100000.0f))
                return "bad position";
        return nullptr;
    }

    void havenEsSaveFileClosed(uint8_t *rdram, const std::filesystem::path &file, bool written)
    {
        const std::string name = file.filename().string(); // hs<2-digit slot><info>
        if (name.size() < 4u || name.compare(0, 2, "hs") != 0 || !std::isdigit(static_cast<unsigned char>(name[2])) ||
            !std::isdigit(static_cast<unsigned char>(name[3])))
            return;
        uint8_t save[80];
        std::FILE *f = _wfopen(file.c_str(), L"rb");
        const bool haveSave = f && std::fread(save, 1, sizeof(save), f) == sizeof(save);
        if (f)
            std::fclose(f);
        if (!haveSave)
            return;
        std::error_code ec;
        const std::filesystem::path dir = file.parent_path().parent_path().parent_path() / "exact_spots";
        const std::filesystem::path spotPath = dir / ("slot" + name.substr(2, 2) + ".bin");

        if (!written)
        {
            s_esPending = false;
            f = _wfopen(spotPath.c_str(), L"rb");
            if (!f)
                return;
            const size_t got = std::fread(&s_esSpot, 1, sizeof(s_esSpot), f);
            std::fclose(f);
            const bool ok = got == sizeof(s_esSpot) || got == kEsSizeWithoutMusic;
            if (got != sizeof(s_esSpot))
                s_esSpot.music = kEsMusicUnknown;
            s_esPending = ok && !std::memcmp(s_esSpot.magic, kEsMagic, 8) && !std::memcmp(s_esSpot.save, save, 80) &&
                          s_esSpot.levelCount <= kEsMaxLevels && std::memchr(s_esSpot.level, 0, 32);
            std::fprintf(stderr, "[haven-spot] slot %s read: %s\n", name.substr(2, 2).c_str(),
                         s_esPending ? "exact spot found" : "exact spot is from another save, ignored");
            if (s_esPending && havenEsCutsceneLevel(s_esSpot.level)) // written before such levels were left out
            {
                s_esPending = false;
                std::fprintf(stderr, "[haven-spot] %s is a cutscene level: using the save's own start point\n", s_esSpot.level);
            }
            return;
        }

        static HavenExactSpot s; // too big for a guest thread's host stack
        std::memset(&s, 0, sizeof(s));
        std::memcpy(s.magic, kEsMagic, 8);
        std::memcpy(s.save, save, 80);
        if (const char *why = havenEsCapture(rdram, s))
        {
            std::filesystem::remove(spotPath, ec);
            std::fprintf(stderr, "[haven-spot] slot %s saved without an exact spot: %s\n", name.substr(2, 2).c_str(), why);
            return;
        }
        std::filesystem::create_directories(dir, ec);
        std::filesystem::path tmp = spotPath;
        tmp += ".tmp";
        f = _wfopen(tmp.c_str(), L"wb");
        bool ok = f && std::fwrite(&s, 1, sizeof(s), f) == sizeof(s);
        if (f && std::fclose(f) != 0)
            ok = false;
        if (ok)
        {
            std::filesystem::rename(tmp, spotPath, ec);
            ok = !ec;
        }
        std::fprintf(stderr, "[haven-spot] slot %s: %s %s (%.2f %.2f %.2f)\n", name.substr(2, 2).c_str(),
                     ok ? "saved" : "FAILED to save", s.level, s.pos[0], s.pos[1], s.pos[2]);
    }

    void havenEsSetNameHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (s_esLoading && !s_esRecord && havenEsU32(rdram, kEsLevelCount) == s_esSpot.levelCount)
        {
            for (uint32_t i = 0; i < s_esSpot.levelCount && !s_esRecord; ++i)
                if (havenEsLevelName(rdram, kEsLevels + i * kEsLevelStride) == s_esSpot.level)
                    s_esRecord = kEsLevels + i * kEsLevelStride;
            if (s_esRecord)
            {
                for (uint32_t i = 0; i < s_esSpot.levelCount; ++i)
                    std::memcpy(havenEsPtr(rdram, kEsLevels + i * kEsLevelStride + 0x140u), s_esSpot.flags[i], 12);
                std::memcpy(havenEsPtr(rdram, kEsItems), s_esSpot.items, sizeof(s_esSpot.items));
                std::memcpy(havenEsPtr(rdram, kEsItemsCkpt), s_esSpot.items, sizeof(s_esSpot.items));
                uint8_t *start = havenEsPtr(rdram, s_esRecord + 0xB0u); // start position + facing
                std::memcpy(s_esStartPos, start, 16);
                const float pos[3] = {s_esSpot.pos[0], s_esSpot.pos[1] + 0.05f, s_esSpot.pos[2]};
                std::memcpy(start, pos, 12);
                std::memcpy(start + 12, &s_esSpot.angle, 4);
                SET_GPR_U32(ctx, 4, havenEsU32(rdram, s_esRecord + 0x14u));
                std::fprintf(stderr, "[haven-spot] loading %s at (%.2f %.2f %.2f)\n", s_esSpot.level, pos[0], pos[1], pos[2]);
            }
        }
        LevConSetName_0x2f5880(rdram, ctx, runtime);
    }

    // RestartGame gives up the host stack while it waits (it returns here early and is resumed later), so nothing can
    // be done "after" it. Its last step for the level is LevConSaveStartInfo; havenEsSaveStartHook finishes there.
    void havenEsRestartHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        s_esLoading = s_esPending && GPR_U32(ctx, 4) == kEsSaveStartName;
        if (s_esPending)
            std::fprintf(stderr, "[haven-spot] restart from 0x%x (%s)\n", GPR_U32(ctx, 4),
                         s_esLoading ? "the loaded save" : "not the loaded save");
        s_esPending = false;
        s_esRecord = 0u;
        s_esMusicDue = false;
        s_esLevelMusic = kEsMusicUnknown;
        s_esPlaceUntil = 0u;
        s_esWatchUntil = 0u;
        RestartGame_0x294620(rdram, ctx, runtime);
    }

    void havenEsSaveStartHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool finish = s_esLoading && GPR_U32(ctx, 31) == 0x294BE0u; // called from RestartGame
        LevConSaveStartInfo_0x2f7a70(rdram, ctx, runtime);
        if (!finish)
            return;
        s_esLoading = false;
        if (!s_esRecord)
        {
            std::fprintf(stderr, "[haven-spot] level %s not found, started normally\n", s_esSpot.level);
            return;
        }
        std::memcpy(havenEsPtr(rdram, s_esRecord + 0xB0u), s_esStartPos, 16);
        s_esRecord = 0u;
        s_esMusicDue = true;
        s_esPlaceLevel = havenEsU32(rdram, kEsCurLevel);
        s_esPlaceUntil = havenEsU32(rdram, kEsFrameCounter) + 600u; // ~10 s
        s_esWatchStart = havenEsU32(rdram, kEsFrameCounter);
        s_esWatchUntil = s_esWatchStart + 2400u; // ~40 s
        s_esWatchSawIntro = false;
        s_esWatchControlFrames = 0u;
        s_esArenaUntil = 0u;
        if (s_esSpot.level == std::string("newarena") && (havenEsU32(rdram, s_esPlaceLevel + 0x140u) & 4u))
            s_esArenaUntil = s_esWatchStart + 600u;
        for (uint32_t i = 0; i < s_esSpot.levelCount; ++i)
            std::memcpy(havenEsPtr(rdram, kEsLevels + i * kEsLevelStride + 0x14Cu), s_esSpot.flagsCkpt[i], 12);
        std::memcpy(havenEsPtr(rdram, kEsItemsCkpt), s_esSpot.itemsCkpt, sizeof(s_esSpot.itemsCkpt));
        std::memcpy(havenEsPtr(rdram, kEsCkptPos), s_esSpot.ckptPos, 12);
        std::memcpy(havenEsPtr(rdram, kEsCkptAngle), &s_esSpot.ckptAngle, 4);
        float at[3];
        std::memcpy(at, havenEsPtr(rdram, kEsPlayer), 12);
        std::fprintf(stderr, "[haven-spot] restored in %s at (%.2f %.2f %.2f)\n",
                     havenEsLevelName(rdram, havenEsU32(rdram, kEsCurLevel)).c_str(), at[0], at[1], at[2]);
    }

    void havenEsPlayMusicHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // PlayMusicFade(index)
    {
        if (s_esLoading)
            s_esLevelMusic = havenEsMusicId(rdram, static_cast<int32_t>(GPR_U32(ctx, 4)));
        PlayMusicFade_0x2d4180(rdram, ctx, runtime);
    }

    void havenEsMusicHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // LevProgFindStartStringMusic -> music id
    {
        LevProgFindStartStringMusic_0x27ed38(rdram, ctx, runtime);
        if (!s_esMusicDue)
            return;
        s_esMusicDue = false;
        int32_t id = s_esSpot.music;
        if (id == kEsMusicUnknown)
            id = s_esLevelMusic;
        for (uint32_t a = kEsStarts, n = 0; id == kEsMusicUnknown && n < 128u && havenEsU32(rdram, a) != 0u; a += kEsStartStride, ++n)
        {
            const uint32_t level = havenEsU32(rdram, a + 4u);
            const int32_t music = static_cast<int32_t>(havenEsU32(rdram, a + 0xCu));
            if (music >= 0 && level >= 0x100000u && level < 0x2000000u &&
                !std::strncmp(reinterpret_cast<const char *>(havenEsPtr(rdram, level)), s_esSpot.level, 32))
                id = music * 2;
        }
        std::fprintf(stderr, "[haven-spot] music: start point's %d, saved %d, level's own %d -> %d\n",
                     static_cast<int32_t>(GPR_U32(ctx, 2)), s_esSpot.music, s_esLevelMusic, id);
        if (id != kEsMusicUnknown)
            SET_GPR_S32(ctx, 2, id);
    }

    // Some start points have a script that puts Haven on the level's entry spot a moment after the level has started
    // (hometown: script command PlacePlayer then SetCheckPoint, ~1.7 s in), which threw him away from the saved spot.
    // Right after an exact-spot load the first such move is skipped; the SetCheckPoint after it then uses the saved spot.
    void havenEsPlacePlayerHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // executePlacePlayer
    {
        if (s_esPlaceUntil != 0u)
        {
            const uint32_t now = havenEsU32(rdram, kEsFrameCounter);
            const bool skip = havenEsU32(rdram, kEsCurLevel) == s_esPlaceLevel && now <= s_esPlaceUntil;
            s_esPlaceUntil = 0u;
            if (skip)
            {
                float at[3];
                std::memcpy(at, havenEsPtr(rdram, kEsPlayer), 12);
                std::fprintf(stderr, "[haven-spot] level script wanted to move Haven to its entry spot; kept him at (%.2f %.2f %.2f)\n",
                             at[0], at[1], at[2]);
                SET_GPR_U32(ctx, 2, 0u);
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
        }
        float from[3], to[3];
        std::memcpy(from, havenEsPtr(rdram, kEsPlayer), 12);
        const uint32_t target = GPR_U32(ctx, 5) != 0u ? havenEsU32(rdram, GPR_U32(ctx, 5) + 4u) : 0u;
        if (target >= 0x100000u && target < 0x2000000u)
            std::memcpy(to, havenEsPtr(rdram, target), 12);
        else
            to[0] = to[1] = to[2] = 0.0f;
        std::fprintf(stderr, "[haven-spot] level script places Haven: frame %u, (%.2f %.2f %.2f) -> (%.2f %.2f %.2f) in %s\n",
                     havenEsU32(rdram, kEsFrameCounter), from[0], from[1], from[2], to[0], to[1], to[2],
                     havenEsLevelName(rdram, havenEsU32(rdram, kEsCurLevel)).c_str());
        executePlacePlayer_0x2709b0(rdram, ctx, runtime);
    }

    // Some levels play their own entrance on every start whatever the start position (the arena: Haven rides up on the
    // lift and walks to the entrance, with control taken away). Once such an entrance hands control back with Haven away
    // from the saved spot, he is put back there with the game's own SetPlayer + InitGameCamera (what the level scripts'
    // PlacePlayer does). Runs once per frame from ProcessCamera, before the camera is worked out.
    void havenEsProcessCameraHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (s_esArenaUntil != 0u)
        {
            // The arena's rounds were all won when the save was made: skip them (round counter 4 = won, as after the
            // third round); the arena then raises the lift where Haven stands, as it does after winning.
            const uint32_t now = havenEsU32(rdram, kEsFrameCounter);
            const uint32_t state = havenEsU32(rdram, kEsArenaState);
            if (now > s_esArenaUntil || havenEsU32(rdram, kEsCurLevel) != s_esPlaceLevel ||
                havenEsLevelName(rdram, havenEsU32(rdram, kEsCurLevel)) != "newarena")
                s_esArenaUntil = 0u;
            else if (state >= 0x100000u && state < 0x2000000u)
            {
                s_esArenaUntil = 0u;
                const uint32_t round = havenEsU32(rdram, state + 0x14u);
                if (round == 0u)
                {
                    const uint32_t won = 4u;
                    std::memcpy(havenEsPtr(rdram, state + 0x14u), &won, 4);
                }
                std::fprintf(stderr, "[haven-spot] arena: rounds were already won in this save; %s\n",
                             round == 0u ? "skipping them" : "already under way, left alone");
            }
        }
        if (s_esWatchUntil != 0u)
        {
            const uint32_t now = havenEsU32(rdram, kEsFrameCounter);
            const bool noControl = (havenEsU32(rdram, kEsPlayer + 0xE4u) & 4u) != 0u;
            float at[3];
            std::memcpy(at, havenEsPtr(rdram, kEsPlayer), 12);
            const float dx = at[0] - s_esSpot.pos[0], dy = at[1] - s_esSpot.pos[1], dz = at[2] - s_esSpot.pos[2];
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (now > s_esWatchUntil || havenEsU32(rdram, kEsCurLevel) != s_esPlaceLevel)
                s_esWatchUntil = 0u;
            else if (noControl)
            {
                s_esWatchSawIntro = true;
                s_esWatchControlFrames = 0u;
            }
            else if (s_esWatchSawIntro && ++s_esWatchControlFrames < 20u)
                ; // an entrance can hand control back for a moment between its parts: wait for it to stay back
            else if (!s_esWatchSawIntro && now > s_esWatchStart + 300u)
                s_esWatchUntil = 0u; // no entrance in the first 5 s: nothing to undo
            else if (s_esWatchSawIntro && d2 <= 0.25f)
                s_esWatchUntil = 0u; // control is back and Haven is on the spot: done
            else if (s_esWatchSawIntro)
            {
                // Decided once, on the first frame with control back; never later (a jump must not set it off).
                s_esWatchUntil = 0u;
                const R5900Context saved = *ctx;
                const uint32_t sp = GPR_U32(ctx, 29) - 0x40u;
                const float pos[3] = {s_esSpot.pos[0], s_esSpot.pos[1] + 0.05f, s_esSpot.pos[2]};
                std::memcpy(havenEsPtr(rdram, sp + 0x20u), pos, 12);
                SET_GPR_U32(ctx, 29, sp);
                SET_GPR_U32(ctx, 4, sp + 0x20u);
                SET_GPR_U32(ctx, 5, static_cast<uint32_t>(s_esSpot.angle));
                SET_GPR_U32(ctx, 31, saved.pc);
                ctx->pc = 0x299738u;
                SetPlayer_0x299738(rdram, ctx, runtime);
                SET_GPR_U32(ctx, 29, sp);
                SET_GPR_U32(ctx, 4, static_cast<uint32_t>(s_esSpot.angle));
                SET_GPR_U32(ctx, 31, saved.pc);
                ctx->pc = 0x2A3080u;
                InitGameCamera_0x2a3080(rdram, ctx, runtime);
                *ctx = saved;
                std::fprintf(stderr, "[haven-spot] level entrance left Haven at (%.2f %.2f %.2f); put him back at (%.2f %.2f %.2f)\n",
                             at[0], at[1], at[2], pos[0], pos[1], pos[2]);
            }
        }
        ProcessCamera_0x2a7b20(rdram, ctx, runtime);
    }

    // Arena ILFX normally chains liftdown to botliftd at 0x2092254.
    // On a direct arena load the lower scene doesn't exist until the ride starts.
    void havenEsBotArenaInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        levbotarena_ILFX_BotArena_0x20242e8(rdram, ctx, runtime);
        const uint32_t upper = havenEsU32(rdram, 0x209710Cu);
        const uint32_t lower = havenEsU32(rdram, 0x2024680u);
        auto scene = [&](uint32_t p, const char *name) {
            return p >= 0x100000u && p <= 0x01ffff50u && !(p & 3u) &&
                   std::memcmp(rdram + p + 8, name, 9) == 0 && havenEsU32(rdram, p + 0x58u);
        };
        if (!scene(upper, "liftdown") || !scene(lower, "botliftd") ||
            havenEsU32(rdram, upper + 0xACu) != 0u)
            return;
        // instNuGCutSceneChain stores the successor at +0xAC. Leave playback
        // and the exact handoff frame to the engine.
        std::memcpy(rdram + upper + 0xACu, &lower, sizeof lower);
        std::fprintf(stderr, "[haven-spot] linked arena descent to lower lift\n");
    }

    void havenArenaPrizeInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        levarena_ILFX_Arena_0x2092028(rdram, ctx, runtime);
        // The arena uses two distinct instances for the same pickup. Keep their
        // visibility, transforms and ownership tests separate. Only share the mesh.
        const uint32_t state = havenEsU32(rdram, kEsArenaState);
        if (state < 0x100000u || state > 0x1ffff00u ||
            !havenEsU32(rdram, state + 0x78u) ||
            havenEsU32(rdram, state + 0x78u) != havenEsU32(rdram, state + 0x80u))
            return;
        auto instance = [&](uint32_t offset, const char *name) -> uint32_t {
            const uint32_t special = havenEsU32(rdram, state + offset);
            if (special < 0x100000u || special > 0x1ffffb8u) return 0;
            const uint32_t label = havenEsU32(rdram, special + 0x44u);
            if (label < 0x100000u || label > 0x1fffff6u ||
                std::memcmp(rdram + label, name, std::strlen(name) + 1)) return 0;
            const uint32_t obj = havenEsU32(rdram, special + 0x40u);
            return obj >= 0x100000u && obj <= 0x1ffffb8u ? obj : 0;
        };
        const uint32_t marker = instance(0x7Cu, "transpkey");
        const uint32_t solid = instance(0x84u, "key02");
        if (marker && solid && marker != solid)
        {
            const uint32_t mesh = havenEsU32(rdram, solid + 0x40u);
            std::memcpy(rdram + marker + 0x40u, &mesh, sizeof mesh);
            std::fprintf(stderr, "[haven-arena] solid key marker active\n");
        }
    }

    // LevConProcess follows the trigger boxes only while the current level equals the last level chosen by a box
    // (0x589470). A script's ActivateLevel (the arena lift, right at the top of the ride) changes the current level
    // alone; if no box agreed first, the two stay apart and no box switches a level again: Haven later walks off the
    // end of the old level's floor. When a script has moved the level on, take it over as the box level as soon as
    // Haven's own position picks that same level. Never before: that would switch straight back to the old level.
    // StopLogic's -1 and a box switch still in progress (box level changed, current level not yet) are left alone.
    void havenLevelBoxSyncHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // LevConCheckLevelActive
    {
        constexpr uint32_t kBoxLevel = 0x589470u;
        static uint32_t s_cur = 0u, s_box = 0u, s_armed = 0u;
        const uint32_t out = GPR_U32(ctx, 5), ra = GPR_U32(ctx, 31);
        const uint32_t cur = havenEsU32(rdram, kEsCurLevel), box = havenEsU32(rdram, kBoxLevel);
        if (cur != s_cur)
        {
            // An exact-spot load also switches the level; Haven is on his saved spot then, so that doesn't count.
            const uint32_t now = havenEsU32(rdram, kEsFrameCounter);
            const bool restored = s_esWatchStart != 0u && cur == s_esPlaceLevel && now - s_esWatchStart < 120u;
            s_esLevelSince = restored ? 0u : (now | 1u);
        }
        if (box != s_box || cur == box)
            s_armed = 0u;
        else if (cur != s_cur)
            s_armed = (s_cur != 0u && box == s_cur) ? cur : 0u;
        if (cur != s_cur || box != s_box)   // rare: once per level change; shows what happens on a death or a load
        {
            float at[3];
            std::memcpy(at, havenEsPtr(rdram, kEsPlayer), 12);
            const std::string c = havenEsLevelName(rdram, cur), b = havenEsLevelName(rdram, box);
            std::fprintf(stderr, "[haven-level] current %s, boxes %s, Haven at (%.2f %.2f %.2f), frame %u\n",
                         c.empty() ? "-" : c.c_str(), b.empty() ? "-" : b.c_str(), at[0], at[1], at[2],
                         havenEsU32(rdram, kEsFrameCounter));
        }
        s_cur = cur;
        s_box = box;
        LevConCheckLevelActive_0x2f5ae8(rdram, ctx, runtime);
        static const bool sync = [] { const char *v = std::getenv("PS2X_LEVEL_BOX_SYNC"); return !(v && v[0] == '0'); }();
        if (!sync || s_armed == 0u || ctx->pc != ra || out == 0u || havenEsU32(rdram, out) != s_armed)
            return;
        std::memcpy(havenEsPtr(rdram, kBoxLevel), &s_armed, 4);
        s_box = s_armed;
        s_armed = 0u;
        s_esLevelSince = havenEsU32(rdram, kEsFrameCounter) | 1u;
        std::fprintf(stderr, "[haven-level] %s was started by a script; level boxes follow Haven again\n",
                     havenEsLevelName(rdram, cur).c_str());
    }

    inline void havenInstallExactSave(PS2Runtime &runtime)
    {
        runtime.registerFunction(0x2092028u, havenArenaPrizeInit);
        if (!runtime.registerFunction(0x2F5AE8u, havenLevelBoxSyncHook))
            std::fprintf(stderr, "[haven-level] level box hook FAILED\n");
        else if (const char *b = std::getenv("PS2X_LEVEL_BOX_SYNC"); b && b[0] == '0')
            std::fprintf(stderr, "[haven-level] level boxes after a script level change: left to the game (PS2X_LEVEL_BOX_SYNC=0)\n");
        const char *v = std::getenv("PS2X_EXACT_SAVE");
        if (!v || v[0] != '1')
        {
            std::fprintf(stderr, "[haven-spot] exact-spot saves: off, the game's own saves only (PS2X_EXACT_SAVE=1 turns them on)\n");
            return;
        }
        const bool ok = runtime.registerFunction(0x20242E8u, havenEsBotArenaInit) &&
                        runtime.registerFunction(0x2F5880u, havenEsSetNameHook) &&
                        runtime.registerFunction(0x294620u, havenEsRestartHook) &&
                        runtime.registerFunction(0x2F7A70u, havenEsSaveStartHook) &&
                        runtime.registerFunction(0x2D4180u, havenEsPlayMusicHook) &&
                        runtime.registerFunction(0x27ED38u, havenEsMusicHook) &&
                        runtime.registerFunction(0x2709B0u, havenEsPlacePlayerHook) &&
                        runtime.registerFunction(0x2A7B20u, havenEsProcessCameraHook);
        if (ok)
            g_havenSaveFileClosed = havenEsSaveFileClosed;
        std::fprintf(stderr, "[haven-spot] exact-spot saves: %s (on because PS2X_EXACT_SAVE=1)\n", ok ? "on" : "FAILED");
    }
}
