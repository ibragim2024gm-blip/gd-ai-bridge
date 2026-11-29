#pragma once
// Wire format shared with gd_ai.py. All values are little-endian.
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace gdai {
    constexpr std::uint16_t PORT = 47635;
    constexpr std::uint8_t VERSION = 0xA2;
    // u8 version, u8 jump, u8 ticks, f32 speed, u8 phase, f32 progress
    constexpr std::size_t REPLY_SIZE = 12;

    // What the script is doing. Only Search shows the loading screen.
    enum class Phase : std::uint8_t {
        Normal = 0,  // AI drives, nothing shown (gd_ai.py)
        Search = 1,  // AI drives, loading screen with progress bar
        Play = 2,    // AI drives a finished path
        Idle = 3,    // hands off, the player plays
        Failed = 4   // no path found
    };

    enum class Msg : std::uint8_t { State = 1, Death = 2, Complete = 3, Level = 4 };

    struct PlayerState {
        std::uint32_t attempt, tick;
        float x, y, yVel, percent, levelLength, speed, size;
        std::uint8_t mode, flags;
        float p2y;
    };

    struct ObjectState {
        float left, bottom, width, height;  // left/bottom are relative to the player
        std::uint16_t type, id;
    };

    struct Reply {
        bool jump;
        std::uint8_t ticks;
        float speed;
        Phase phase;
        float progress;  // percent, 0-100
    };

    class Packet {
    public:
        std::vector<std::uint8_t> bytes;

        template <class T>
        void put(T value) {
            auto offset = bytes.size();
            bytes.resize(offset + sizeof(T));
            std::memcpy(bytes.data() + offset, &value, sizeof(T));
        }

        // frame = u32 length (type + payload), u8 type, payload
        void begin(Msg type) {
            bytes.clear();
            put<std::uint32_t>(0);
            put(static_cast<std::uint8_t>(type));
        }

        void finish() {
            auto length = static_cast<std::uint32_t>(bytes.size() - 4);
            std::memcpy(bytes.data(), &length, 4);
        }

        void state(PlayerState const& p, std::vector<ObjectState> const& objects) {
            begin(Msg::State);
            put(p.attempt); put(p.tick);
            put(p.x); put(p.y); put(p.yVel); put(p.percent);
            put(p.levelLength); put(p.speed); put(p.size);
            put(p.mode); put(p.flags); put(p.p2y);
            put(static_cast<std::uint16_t>(objects.size()));
            for (auto const& o : objects) {
                put(o.left); put(o.bottom); put(o.width); put(o.height);
                put(o.type); put(o.id);
            }
            finish();
        }

        // which level is open, and whether it was started with the AI button
        void level(bool pathfind, std::int32_t id, std::uint32_t hash, std::string const& name) {
            begin(Msg::Level);
            put(static_cast<std::uint8_t>(pathfind ? 1 : 0));
            put(id); put(hash);
            auto length = static_cast<std::uint16_t>(name.size() > 200 ? 200 : name.size());
            put(length);
            for (std::uint16_t i = 0; i < length; i++) put(name[i]);
            finish();
        }

        void end(Msg type, std::uint32_t attempt, float x, float percent) {
            begin(type);
            put(attempt); put(x); put(percent);
            finish();
        }
    };

    inline bool parseReply(std::uint8_t const (&raw)[REPLY_SIZE], Reply& out) {
        if (raw[0] != VERSION) return false;
        out.jump = raw[1] != 0;
        out.ticks = raw[2];
        std::memcpy(&out.speed, raw + 3, 4);
        if (raw[7] > static_cast<std::uint8_t>(Phase::Failed)) return false;
        out.phase = static_cast<Phase>(raw[7]);
        std::memcpy(&out.progress, raw + 8, 4);
        return true;
    }
}
