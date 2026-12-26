// SPDX-License-Identifier: MIT
//
// toe::thp -- the frame layer (include/toe/thp/thp.hpp holds the types).

#include "toe/thp/thp.hpp"

namespace toe::thp {

std::optional<std::string_view> Hello::cap(std::string_view name) const {
    for (const std::string& c : caps) {
        const std::string_view v{c};
        if (v == name) return std::string_view{};
        if (v.size() > name.size() && v.starts_with(name) && v[name.size()] == '=') return v.substr(name.size() + 1);
    }
    return std::nullopt;
}

namespace wire {
void header(std::string& o, Type t, std::uint64_t tab, std::size_t body) {
    put(o, static_cast<std::uint32_t>(1 + 8 + body));
    put(o, t);
    put(o, tab);
}
}  // namespace wire

namespace {
constexpr std::size_t kTakeBuffer = 64u << 10;   ///< a frame's body of this much or more, with less than itself after it in the buffer, is the buffer
constexpr std::size_t kRoomAfter = 1u << 20;     ///< room made for such a frame is for this much of what follows it too (a read's worth)
}

std::optional<Frame> next_frame(std::string& buf, std::size_t& head, bool& bad) {
    if (bad) return std::nullopt;
    const std::string_view have = std::string_view{buf}.substr(head);
    if (have.size() < 4) return std::nullopt;
    wire::Reader r{have};
    std::uint32_t len = 0;
    r.get(len);
    if (len < 9 || len > kMaxFrame) {
        bad = true;
        return std::nullopt;
    }
    const std::size_t whole = 4 + static_cast<std::size_t>(len);
    if (have.size() < whole) {
        // Megabytes to come, and their header says how many: room for all of
        // them now, once. (Left to grow as they arrive, the buffer was made
        // anew and copied each time it doubled, on the thread every link of a
        // keeper waits for.)
        if (len - 9 >= kTakeBuffer && buf.capacity() < head + whole) {
            buf.erase(0, head);
            head = 0;
            buf.reserve(whole + kRoomAfter);
        }
        return std::nullopt;
    }
    Frame f;
    r.get(f.type);
    r.get(f.tab);
    // A big frame (a checkpoint, a snapshot: megabytes): its body is the buffer
    // itself, moved down in place -- not that much new memory and a copy of it
    // in the one turn that completes the frame. What follows it in the buffer
    // is the start of the next frame, a read's worth at most, and that is what
    // is copied. (Only a frame with nothing after it was taken so: a window
    // sends the checkpoints of all its tabs one behind the other, and every
    // one but the last was copied. Four of 8 MB, read a megabyte a turn: the
    // longest turn 3.6 to 4.1 ms, and 1.8 to 2.1 with this and the room
    // above; three of 24 MB, 7.7 to 8.6 and 5.5 to 5.7.)
    if (len - 9 >= kTakeBuffer && have.size() - whole < len - 9) {
        std::string rest{have.substr(whole)};
        buf.resize(head + whole);
        buf.erase(0, head + kHeader);
        f.body = std::move(buf);
        buf = std::move(rest);
        head = 0;
        return f;
    }
    f.body.assign(have.substr(kHeader, len - 9));
    head += whole;
    // drop the consumed prefix when it is most of the buffer, not per frame
    if (head == buf.size()) {
        buf.clear();
        head = 0;
    } else if (head > (64u << 10) && head * 2 > buf.size()) {
        buf.erase(0, head);
        head = 0;
    }
    return f;
}

}  // namespace toe::thp
