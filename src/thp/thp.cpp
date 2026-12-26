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
constexpr std::size_t kTakeBuffer = 64u << 10;   ///< a frame's body of this much or more, alone at the buffer's end, is the buffer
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
    if (have.size() < 4 + static_cast<std::size_t>(len)) return std::nullopt;
    Frame f;
    r.get(f.type);
    r.get(f.tab);
    // A big frame that is all there is left (a checkpoint, a snapshot: megabytes):
    // its body is the buffer itself, moved down in place -- not that much new
    // memory and a copy of it in the one turn that completes the frame.
    if (len - 9 >= kTakeBuffer && have.size() == 4 + static_cast<std::size_t>(len)) {
        buf.erase(0, head + kHeader);
        f.body = std::move(buf);
        buf.clear();
        head = 0;
        return f;
    }
    f.body.assign(have.substr(kHeader, len - 9));
    head += 4 + static_cast<std::size_t>(len);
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
