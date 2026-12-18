// SPDX-License-Identifier: LGPL-2.0-or-later
//
// VT / ANSI escape-sequence parser.
//
// A byte-driven state machine after Paul Williams' DEC ANSI parser
// (https://vt100.net/emu/dec_ansi_parser). We keep the state set explicit and
// emit strongly-typed Actions via a visitor callback rather than mutating a
// terminal directly — the parser stays a pure function of (state, byte), which
// makes it unit-testable in isolation from rendering and the PTY.

#ifndef TOE_VT_PARSER_HPP
#define TOE_VT_PARSER_HPP

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <variant>

#include "toe/vt/simd_scan.hpp"
#include <vector>

namespace toe::vt {

// --- typed actions ---------------------------------------------------------
// A decoded UTF-8 codepoint to place at the cursor.
struct Print {
    char32_t cp{};
};

// A contiguous run of printable ASCII (0x20-0x7E) to place at the cursor — the
// hot path under any flood. Batching a whole run into one action avoids a
// per-character variant construction + visit + apply() dispatch. The view is
// valid only for the duration of the sink call (it points into the fed bytes).
struct PrintRun {
    std::string_view text;
};

// A C0/C1 control (BS, LF, CR, BEL, HT, ...). Raw byte value.
struct Execute {
    std::uint8_t byte{};
};

// A final CSI dispatch, e.g. ESC [ 1 ; 31 m  ->  {params:{1,31}, final:'m'}.
struct CsiDispatch {
    std::span<const int> params;
    // Parallel to params: sub[i] is true when param i was joined to param i-1
    // by a COLON (a sub-parameter), e.g. SGR 4:3 (curly underline) or
    // 38:2:r:g:b. Distinguishes ':' from ';' so those can be handled correctly.
    std::span<const std::uint8_t> sub;
    // Bit i set: param i had no digits ("CSI ;5 H"). It reads as 0 in
    // `params`; xterm calls it DEFAULT, and a few controls (window ops) treat
    // omitted and 0 differently. Params past 31 are never asked about.
    std::uint32_t omitted = 0;
    [[nodiscard]] bool is_omitted(std::size_t i) const noexcept { return i < 32 && ((omitted >> i) & 1u); }
    std::string_view intermediates; // collected intermediate bytes (0x20-0x2F)
    char final{};
    bool private_marker{}; // leading '?' etc. (0x3C-0x3F)
    char marker{};         // the private marker byte, if any
};

// A simple ESC dispatch that isn't a CSI, e.g. ESC c (RIS), ESC ( B.
struct EscDispatch {
    std::string_view intermediates;
    char final{};
};

// A completed OSC string, e.g. ESC ] 0 ; title BEL  ->  {"0;title"}.
struct OscDispatch {
    std::string_view data;
    bool bel = false; // terminated by BEL (else ST): replies use the same
};

// A completed DCS (Device Control String), e.g. ESC P + q <hex> ST for
// XTGETTCAP. `prefix` is the intermediate/final that selects the DCS kind
// (e.g. "+q"), `data` is the payload up to ST.
struct DcsDispatch {
    std::string_view prefix; // intermediates + final byte, e.g. "+q", "$q"
    std::string_view data;   // payload between the final and ST
};

// A completed APC (Application Program Command) string: ESC _ <data> ST. The
// kitty graphics protocol lives here (ESC _ G <control> ; <payload> ST).
struct ApcDispatch {
    std::string_view data; // everything between ESC _ and ST
};

using Action =
    std::variant<Print, PrintRun, Execute, CsiDispatch, EscDispatch, OscDispatch, DcsDispatch,
                 ApcDispatch>;

// How long a string sequence (OSC, DCS, APC) may grow. The bytes come from an
// untrusted child, so none may make the parser hold unbounded memory: past
// its limit a string's payload is freed at once, the rest of it is read and
// dropped up to its terminator, and it is never dispatched (a cut OSC 52 or
// image would be wrong, not short). Each is far above real use: OSC 52
// carries a clipboard (8 MiB of base64 is 6 MiB of text), DCS a sixel
// picture, APC a kitty graphics chunk (4 KiB by the protocol; a client that
// doesn't chunk still fits).
struct StringLimits {
    std::size_t osc = std::size_t{8} << 20;
    std::size_t dcs = std::size_t{64} << 20;
    std::size_t apc = std::size_t{64} << 20;
};

// --- the parser ------------------------------------------------------------
class Parser {
public:
    // Feed a chunk of PTY bytes. `sink(Action)` is invoked in order for every
    // decoded action. The parser retains partial-sequence state across calls,
    // so streaming works with arbitrary chunk boundaries.
    template <typename Sink>
    void feed(std::span<const char> bytes, Sink &&sink);

    void set_limits(const StringLimits &l) noexcept { limits_ = l; }
    [[nodiscard]] const StringLimits &limits() const noexcept { return limits_; }
    /// Strings dropped for passing their limit, since construction.
    [[nodiscard]] std::uint64_t oversize_strings() const noexcept { return oversize_; }

    // Fixed caps on the small parts of a sequence (more is malformed: the
    // sequence is read to its end and ignored, as DEC and xterm do).
    static constexpr std::size_t kMaxIntermediates = 2;   // ESC $ ( C, CSI ? Ps $ p
    static constexpr std::size_t kMaxDcsPrefix = 32;      // params + intermediates + final
    // A string buffer that grew past this is released once its string ends,
    // so one big paste or picture doesn't pin its memory for the session.
    static constexpr std::size_t kKeepCapacity = std::size_t{64} << 10;

private:
    enum class State : std::uint8_t {
        Ground,
        Escape,
        EscapeIntermediate,
        CsiEntry,
        CsiParam,
        CsiIntermediate,
        CsiIgnore,
        OscString,
        DcsEntry,        // just saw ESC P
        DcsPassthrough,  // collecting the DCS payload until ST
        DcsIgnore,
        ApcString,       // ESC _ ... ST (kitty graphics)
        SosPmString,     // ESC X / ESC ^ ... ST (ignored)
        // UTF-8 continuation is handled inline in Ground via utf8_.
    };

    template <typename Sink>
    void step(std::uint8_t b, Sink &sink);

    template <typename Sink>
    void ground_byte(std::uint8_t b, Sink &sink);

    // A multi-byte character interrupted (by a control, ESC, CAN/SUB) ends
    // there as U+FFFD, before the interruption acts: its continuation bytes
    // can never be joined to it across another action.
    template <typename Sink>
    void utf8_abort(Sink &sink) {
        if (utf8_remaining_ > 0) {
            utf8_remaining_ = 0;
            sink(Action{Print{U'\uFFFD'}});
        }
    }

    // --- strings: OSC, DCS passthrough / ignore, APC, SOS / PM ----------------
    [[nodiscard]] bool in_string() const noexcept {
        return state_ == State::OscString || state_ == State::DcsPassthrough || state_ == State::DcsIgnore ||
               state_ == State::ApcString || state_ == State::SosPmString;
    }
    void begin_string(State s) noexcept;
    void release_string() noexcept;
    template <typename Sink>
    void string_byte(std::uint8_t b, Sink &sink);
    template <typename Sink>
    void end_string(bool bel, Sink &sink);
    void store(std::uint8_t b);
    void store_run(const std::uint8_t *p, std::size_t n);
    [[nodiscard]] std::size_t limit() const noexcept {
        return state_ == State::OscString ? limits_.osc : state_ == State::ApcString ? limits_.apc : limits_.dcs;
    }
    void oversize() noexcept;
    // The shape of the UTF-8 in a string (no validation): how many
    // continuation bytes the current character still has, and its lead. A
    // 0x9C is 8-bit ST only where it can't be a continuation (Ü is C3 9C).
    void str_track(std::uint8_t b) noexcept {
        if (b >= 0xC2 && b <= 0xF4) {
            str_utf8_ = static_cast<std::uint8_t>(b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : 1);
            str_lead_ = b;
        } else if ((b & 0xC0) == 0x80 && str_utf8_ > 0) {
            --str_utf8_;
        } else {
            str_utf8_ = 0;
        }
    }

    void collect(std::uint8_t b) {
        if (intermediates_.size() < kMaxIntermediates) intermediates_.push_back(static_cast<char>(b));
        else ignore_ = true;
    }

    void clear_csi() noexcept;
    template <typename Sink>
    void csi_dispatch(std::uint8_t final, Sink &sink);

    // Is `b` a valid SECOND byte for the multi-byte sequence in progress?
    // This is where overlong encodings, surrogates and out-of-range
    // codepoints are caught (Unicode Table 3-7): the lead byte alone can't
    // tell, but lead+second can.
    [[nodiscard]] bool utf8_second_ok(std::uint8_t b) const noexcept {
        if (utf8_need_ == 2) { // 3-byte: E0 needs A0..BF, ED needs 80..9F
            if (utf8_cp_ == 0x0 && b < 0xA0) return false;  // E0: overlong
            if (utf8_cp_ == 0xD && b >= 0xA0) return false; // ED: surrogate
        } else if (utf8_need_ == 3) { // 4-byte: F0 needs 90..BF, F4 needs 80..8F
            if (utf8_cp_ == 0x0 && b < 0x90) return false; // F0: overlong
            if (utf8_cp_ == 0x4 && b >= 0x90) return false; // F4: > U+10FFFF
        }
        return true;
    }

    // Largest value a CSI/DCS parameter can hold. A child can send an
    // unbounded run of digits, so accumulation must saturate rather than
    // overflow (which is UB). 65535 matches xterm's cap and is far beyond any
    // meaningful row, column or SGR value.
    static constexpr int kParamMax = 65535;

    // One-pass parse of a complete ESC [ ... final in [p, end); returns the
    // byte after it, or null to let the state machine take it.
    template <typename Sink>
    const std::uint8_t *csi_fast(const std::uint8_t *p, const std::uint8_t *end, Sink &sink);

    // A run of complete, well-formed multi-byte UTF-8 scalars at [p, end)
    // (CJK, box drawing, symbols), decoded in one pass and handed over as
    // codepoints; returns the byte after it, or null when [p] doesn't start
    // one (the state machine then takes the byte).
    template <typename Sink>
    const std::uint8_t *utf8_fast(const std::uint8_t *p, const std::uint8_t *end, Sink &sink);

    State state_{State::Ground};

    // CSI parameters a sequence keeps: xterm keeps 30, DEC 16. More are
    // read and dropped (their digits accumulate into a slot nothing reads),
    // so a child sending a million ';' costs nothing -- it grew a vector.
    static constexpr std::size_t kMaxParams = 64;
    template <class T>
    struct ParamBuf {
        std::array<T, kMaxParams + 1> v{};   // [kMaxParams]: where params past the cap go
        std::size_t n = 0;                   // pushed (may pass the cap)
        void clear() noexcept { n = 0; }
        void push_back(T x) noexcept { v[n < kMaxParams ? n : kMaxParams] = x; ++n; }
        [[nodiscard]] T &back() noexcept { return v[n - 1 < kMaxParams ? n - 1 : kMaxParams]; }
        [[nodiscard]] std::size_t size() const noexcept { return n < kMaxParams ? n : kMaxParams; }
        [[nodiscard]] bool empty() const noexcept { return n == 0; }
        [[nodiscard]] std::span<const T> span() const noexcept { return {v.data(), size()}; }
    };

    // CSI accumulation
    ParamBuf<int> params_{};
    ParamBuf<std::uint8_t> param_sub_{};     // colon-joined flag per param
    std::uint32_t param_omit_{0};            // bit i: param i had no digits
    bool param_digits_{false};               // the current param has a digit
    bool param_started_{false};
    std::string intermediates_{};
    char marker_{0};
    bool private_marker_{false};
    bool ignore_{false};                     // too many intermediates: read to the end, not dispatched

    // The string being read (one at a time: OSC, DCS or APC payload)
    std::string str_{};
    std::string dcs_prefix_{};   // DCS params + intermediates + final ("+q", "$q", "0;1q")
    bool str_esc_{false};        // saw ESC: ST if '\\' follows, else the string is abandoned
    bool str_drop_{false};       // past its limit: read to its end, never dispatched
    std::uint8_t str_utf8_{0};
    std::uint8_t str_lead_{0};
    StringLimits limits_{};
    std::uint64_t oversize_{0};

    // UTF-8 decoding of printable text in Ground.
    char32_t utf8_cp_{0};
    int utf8_remaining_{0};
    int utf8_need_{0}; // continuation bytes the current sequence started with
};

} // namespace toe::vt

#include "toe/vt/parser.inl"

#endif // TOE_VT_PARSER_HPP
