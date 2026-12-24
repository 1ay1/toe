// SPDX-License-Identifier: MIT
//
// toe::thp::inband -- THP inside a tty (docs/THP.md §2.2, §4.2).
//
// The same frames as a direct link, carried as APC strings in the stream a
// terminal already shows -- so `ssh dev`, typed in any tab, can offer dev's
// tabs: no second connection, no second login, no port.
//
//     host -> terminal (output)   ESC _ thp ; <base64 frame> ESC \
//     terminal -> host (input)    ESC _ thp ; <key> ; <base64 frame> ESC \
//     a part of a longer frame    thp+ instead of thp;
//     discovery                   ESC _ thp ? 1 ESC \  ESC [ c        (host asks; DA1 after it)
//                                 ESC _ thp ! 1 ; <key> ESC \           (terminal answers, before DA1's reply)
//
// A terminal's VT parser already hands it APC strings (toe: vt::ApcDispatch);
// a host reading its stdin finds them with Scanner. Everything here is pure.

#ifndef TOE_THP_INBAND_HPP
#define TOE_THP_INBAND_HPP

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "toe/thp/thp.hpp"

namespace toe::thp::inband {

inline constexpr std::size_t kPart = 3072;   ///< frame bytes per APC string (4096 base64 characters)
/// The carrier's own revision: the number in the question and its answer.
/// Not the protocol's version -- that is `hello.version`, said once the link is up.
inline constexpr std::uint16_t kCarrier = 1;

/// RFC 4648 §4, with padding.
[[nodiscard]] std::string encode_base64(std::string_view bytes);
/// Strict: anything that is not canonical base64 is nullopt (an APC string
/// is never "mostly" a frame).
[[nodiscard]] std::optional<std::string> decode_base64(std::string_view text);

// ── writing ─────────────────────────────────────────────────────────────────

/// Host -> terminal: the APC string(s) carrying one encoded frame.
[[nodiscard]] std::string wrap(std::string_view frame);
/// Terminal -> host: the same, signed with the discovery key.
[[nodiscard]] std::string wrap(std::string_view frame, std::string_view key);
/// The host's question, with the DA1 that tells it "no" when no answer comes first.
[[nodiscard]] std::string query(std::uint16_t version = kCarrier);
/// The terminal's answer (on the input stream).
[[nodiscard]] std::string answer(std::string_view key, std::uint16_t version = kCarrier);

// ── reading ─────────────────────────────────────────────────────────────────

/// What one APC string's data (between `ESC _` and the ST) says.
struct Query { std::uint16_t version = 0; };
struct Answer { std::uint16_t version = 0; std::string key; };
struct Part {
    std::string key;     ///< "" on the output direction
    std::string bytes;   ///< decoded
    bool last = true;    ///< `thp;` (false: `thp+`, more follows)
};
using Apc = std::variant<Query, Answer, Part>;

/// nullopt: not a THP string (someone else's APC), or a damaged one.
[[nodiscard]] std::optional<Apc> parse(std::string_view apc_data);

/// Parts -> typed messages for one direction. With a key (the host reading
/// input), a part that does not carry it is refused: a paste or a `cat`'d
/// file can never speak for the terminal (§2.2).
template <class Set>
class Unwrapper {
  public:
    explicit Unwrapper(std::string key = {}) : key_(std::move(key)) {}
    /// False: refused (wrong key) -- drop it.
    bool feed(const Part& p) {
        if (p.key != key_) return false;
        in_.feed(p.bytes);
        return true;
    }
    std::optional<Set> next() { return in_.next(); }
    [[nodiscard]] bool bad() const noexcept { return in_.bad(); }

  private:
    std::string key_;
    Decoder<Set> in_;
};

/// A host reading its stdin: THP's APC strings out of the stream, every
/// other byte (keys, pastes, other APCs) passed through unchanged, in order.
/// Strings may arrive split across reads.
class Scanner {
  public:
    struct Piece {
        enum class Kind : std::uint8_t { text, apc } kind = Kind::text;
        std::string data;   ///< text: bytes to pass on; apc: the THP string's data (starts "thp")
    };
    /// Feed bytes; take the pieces they complete.
    void feed(std::string_view bytes, std::vector<Piece>& out);
    /// Bytes held back because they may start a THP string (an ESC at the
    /// end of a read): give them up as text after a quiet moment.
    void flush(std::vector<Piece>& out);

  private:
    enum class State : std::uint8_t { text, esc, apc, apc_esc } state_ = State::text;
    std::string text_, apc_;
    static constexpr std::size_t kMaxApc = 1u << 20;
};

}  // namespace toe::thp::inband

#endif  // TOE_THP_INBAND_HPP
