// SPDX-License-Identifier: LGPL-2.0-or-later
//
// Template implementation of toe::vt::Parser. Included by parser.hpp.
//
// The state machine is Paul Williams' DEC parser (vt100.net/emu/dec_ansi_parser)
// in a UTF-8 terminal:
//   * text is UTF-8, decoded per Unicode's recommended practice (a maximal
//     ill-formed subpart becomes one U+FFFD, and the byte that ended it is
//     read again); a character interrupted by a control, ESC, CAN or SUB is
//     U+FFFD BEFORE the interruption acts, never joined across it;
//   * the "anywhere" transitions hold in every state: ESC starts a sequence,
//     CAN and SUB cancel the one in progress (and are executed);
//   * a string (OSC, DCS, APC, SOS, PM) ends only at its terminator -- BEL
//     (OSC), ST as ESC \, 8-bit ST 0x9C where it isn't a UTF-8 continuation,
//     or ST written as UTF-8 (C2 9C) -- and only then is dispatched; ESC with
//     anything else, CAN or SUB abandons it; past its limit it is dropped.
// Fast paths (an ASCII run, a C0, a one-pass CSI, a UTF-8 run, a string
// payload run) emit exactly what the byte-at-a-time machine would; the tests
// feed every input both ways.

#ifndef TOE_VT_PARSER_INL
#define TOE_VT_PARSER_INL

#include <algorithm>

namespace toe::vt {

namespace detail {
// The two actions that make up nearly every byte of real output -- a run of
// printable ASCII and a C0 control (CR, LF, BS, HT) -- go straight to a sink
// that can take them (`print_run(sv)`, `control(byte)`), without building a
// 64-byte Action variant and dispatching it through a visit table. A plain
// callable sink still gets every Action, as before.
template <typename Sink>
inline void emit_run(Sink &sink, std::string_view text) {
    if constexpr (requires { sink.print_run(text); }) sink.print_run(text);
    else sink(Action{PrintRun{text}});
}
template <typename Sink>
inline void emit_control(Sink &sink, std::uint8_t b) {
    if constexpr (requires { sink.control(b); }) sink.control(b);
    else sink(Action{Execute{b}});
}
// A run of decoded non-ASCII text: one call for a sink that takes it
// (`print_text(span)`), else a Print per codepoint as the state machine sends.
template <typename Sink>
inline void emit_text(Sink &sink, std::span<const char32_t> text) {
    if constexpr (requires { sink.print_text(text); }) sink.print_text(text);
    else for (const char32_t cp : text) sink(Action{Print{cp}});
}
// One decimal digit more, saturating at the cap (no signed overflow, and a
// huge number reads as the cap, not as whatever its first digits were).
[[nodiscard]] constexpr int param_digit(int v, std::uint8_t d, int cap) noexcept {
    return std::min(v * 10 + (d - '0'), cap);   // v <= cap, so v * 10 + 9 can't overflow an int
}
} // namespace detail

inline void Parser::clear_csi() noexcept {
    params_.clear();
    param_sub_.clear();
    param_omit_ = 0;
    param_started_ = false;
    param_digits_ = false;
    intermediates_.clear();
    marker_ = 0;
    private_marker_ = false;
    ignore_ = false;
}

template <typename Sink>
void Parser::csi_dispatch(std::uint8_t final, Sink &sink) {
    // A trailing sub-parameter with no digits still counts as a default 0.
    if (param_started_ && params_.empty()) {
        params_.push_back(0);
        param_sub_.push_back(0);
    }
    if (!params_.empty() && !param_digits_ && params_.size() <= 32) param_omit_ |= 1u << (params_.size() - 1);
    CsiDispatch d;
    d.omitted = param_omit_;
    d.params = params_.span();
    d.sub = param_sub_.span();
    d.intermediates = intermediates_;
    d.final = static_cast<char>(final);
    d.private_marker = private_marker_;
    d.marker = marker_;
    sink(Action{d});
}

// UTF-8 aware handling of a printable (>= 0x20, != 0x7F) Ground byte.
//
// Validation follows the Unicode standard's definition of well-formed UTF-8
// (Table 3-7): a decoder must reject overlong encodings, UTF-16 surrogates
// (U+D800..U+DFFF) and anything above U+10FFFF, substituting U+FFFD. Accepting
// them is a security problem, not just a cosmetic one — an overlong "/" or a
// smuggled NUL can slip past a filter that checks the decoded text.
template <typename Sink>
void Parser::ground_byte(std::uint8_t b, Sink &sink) {
    if (utf8_remaining_ > 0) {
        // A continuation, and (for the second byte) one that can lead
        // somewhere valid: E0 needs A0..BF, ED 80..9F, F0 90..BF, F4 80..8F.
        if ((b & 0xC0) == 0x80 && (utf8_remaining_ != utf8_need_ || utf8_second_ok(b))) {
            utf8_cp_ = (utf8_cp_ << 6) | (b & 0x3F);
            if (--utf8_remaining_ == 0) {
                // U+0080..U+009F are the C1 controls. xterm in UTF-8 mode
                // ignores them when they arrive as text (never printed,
                // never acted on): a program can't smuggle CSI/OSC past a
                // filter as a 2-byte UTF-8 sequence. Only 2-byte sequences
                // can encode them, so 3/4-byte text (CJK, emoji) skips this.
                if (utf8_need_ == 1 && utf8_cp_ < 0xA0) [[unlikely]] return;
                sink(Action{Print{utf8_cp_}});
            }
            return;
        }
        // The character so far is a maximal ill-formed subpart: one U+FFFD.
        // `b` is not part of it -- it is read again below, on its own (so
        // E0 80 is two U+FFFD, as Unicode, WHATWG and Rust decode it).
        sink(Action{Print{U'\uFFFD'}});
        utf8_remaining_ = 0;
    }

    if (b < 0x80) {
        sink(Action{Print{static_cast<char32_t>(b)}});
    } else if ((b & 0xE0) == 0xC0) {
        // C0/C1 are overlong leads (they could only encode < U+0080).
        if (b < 0xC2) {
            sink(Action{Print{U'\uFFFD'}});
            return;
        }
        utf8_cp_ = b & 0x1F;
        utf8_remaining_ = utf8_need_ = 1;
    } else if ((b & 0xF0) == 0xE0) {
        utf8_cp_ = b & 0x0F;
        utf8_remaining_ = utf8_need_ = 2;
    } else if ((b & 0xF8) == 0xF0) {
        // F5..F7 would start a codepoint above U+10FFFF.
        if (b > 0xF4) {
            sink(Action{Print{U'\uFFFD'}});
            return;
        }
        utf8_cp_ = b & 0x07;
        utf8_remaining_ = utf8_need_ = 3;
    } else {
        // 0x80..0xBF stray continuation, or 0xF8..0xFF (never valid UTF-8).
        sink(Action{Print{U'\uFFFD'}});
    }
}

// --- strings ------------------------------------------------------------------

inline void Parser::release_string() noexcept {
    str_.clear();
    if (str_.capacity() > kKeepCapacity) std::string{}.swap(str_);
    str_esc_ = false;
    str_drop_ = false;
    str_utf8_ = 0;
    str_lead_ = 0;
}

inline void Parser::begin_string(State s) noexcept {
    release_string();
    state_ = s;
}

inline void Parser::oversize() noexcept {
    str_drop_ = true;
    ++oversize_;
    std::string{}.swap(str_);   // the memory goes now, not when the string ends
}

// One payload byte: kept by OSC (but not its C0s), DCS and APC; read and
// dropped by DCS-ignore, SOS and PM.
inline void Parser::store(std::uint8_t b) {
    if (state_ == State::OscString ? b < 0x20 : state_ != State::DcsPassthrough && state_ != State::ApcString) return;
    if (str_drop_) return;
    if (str_.size() >= limit()) { oversize(); return; }
    str_.push_back(static_cast<char>(b));
}

// A run of payload bytes with no special byte in it (string_run's answer).
inline void Parser::store_run(const std::uint8_t *p, std::size_t n) {
    if ((state_ == State::OscString || state_ == State::DcsPassthrough || state_ == State::ApcString) && !str_drop_) {
        if (str_.size() + n > limit()) oversize();
        else str_.append(reinterpret_cast<const char *>(p), n);
    }
    // The UTF-8 shape after the run is fixed by its last four bytes: a lead
    // further back has been finished or broken by then.
    if (n >= 4) {
        str_utf8_ = 0;
        p += n - 4;
        n = 4;
    }
    for (std::size_t i = 0; i < n; ++i) str_track(p[i]);
}

template <typename Sink>
void Parser::end_string(bool bel, Sink &sink) {
    const State s = state_;
    state_ = State::Ground;
    if (!str_drop_) {
        if (s == State::OscString) sink(Action{OscDispatch{str_, bel}});
        else if (s == State::DcsPassthrough) sink(Action{DcsDispatch{dcs_prefix_, str_}});
        else if (s == State::ApcString) sink(Action{ApcDispatch{str_}});
    }
    release_string();
}

template <typename Sink>
void Parser::string_byte(std::uint8_t b, Sink &sink) {
    if (str_esc_) {
        str_esc_ = false;
        if (b == '\\') { end_string(false, sink); return; }
        // ESC + anything else: the string is abandoned, undispatched, and
        // the ESC starts a new sequence with this byte (ECMA-48 5.6, xterm).
        release_string();
        state_ = State::Escape;
        step(b, sink);
        return;
    }
    switch (b) {
    case 0x1B:
        str_esc_ = true;
        return;
    case 0x18: case 0x1A:   // CAN, SUB: cancelled
        release_string();
        state_ = State::Ground;
        detail::emit_control(sink, b);
        return;
    case 0x07:   // BEL ends an OSC (xterm); in a DCS or APC it's payload
        if (state_ == State::OscString) { end_string(true, sink); return; }
        break;
    case 0x9C:
        if (str_utf8_ == 0) { end_string(false, sink); return; }   // 8-bit ST
        if (str_utf8_ == 1 && str_lead_ == 0xC2) {                   // U+009C: ST as UTF-8
            if (!str_drop_ && !str_.empty() && static_cast<std::uint8_t>(str_.back()) == 0xC2) str_.pop_back();
            end_string(false, sink);
            return;
        }
        break;   // a continuation (\u00dc is C3 9C): payload
    default:
        break;
    }
    str_track(b);
    store(b);
}

// --- the state machine ----------------------------------------------------------

template <typename Sink>
void Parser::step(std::uint8_t b, Sink &sink) {
    // Strings end at their own terminators, ESC, CAN and SUB included.
    if (in_string()) {
        string_byte(b, sink);
        return;
    }
    // Anywhere: ESC starts a sequence (abandoning one in progress), CAN and
    // SUB cancel it. Either ends a half-read UTF-8 character first.
    if (b == 0x1B) {
        utf8_abort(sink);
        state_ = State::Escape;
        return;
    }
    if (b == 0x18 || b == 0x1A) {
        utf8_abort(sink);
        state_ = State::Ground;
        detail::emit_control(sink, b);
        return;
    }

    switch (state_) {
    case State::Ground:
        if (b < 0x20 || b == 0x7F) {
            utf8_abort(sink);
            detail::emit_control(sink, b);
        } else {
            ground_byte(b, sink);
        }
        break;

    case State::Escape:
        clear_csi();
        if (b == '[') {
            state_ = State::CsiEntry;
        } else if (b == ']') {
            begin_string(State::OscString);
        } else if (b == 'P') { // DCS (Device Control String)
            dcs_prefix_.clear();
            state_ = State::DcsEntry;
        } else if (b == '_') { // APC (kitty graphics)
            begin_string(State::ApcString);
        } else if (b == 'X' || b == '^') { // SOS / PM: a string nobody acts on
            begin_string(State::SosPmString);
        } else if (b >= 0x20 && b <= 0x2F) { // intermediate
            collect(b);
            state_ = State::EscapeIntermediate;
        } else if (b >= 0x30 && b <= 0x7E) { // final
            sink(Action{EscDispatch{intermediates_, static_cast<char>(b)}});
            state_ = State::Ground;
        } else if (b < 0x20) {
            detail::emit_control(sink, b);
        }
        // DEL and bytes >= 0x80: ignored
        break;

    case State::EscapeIntermediate:
        if (b >= 0x20 && b <= 0x2F) {
            collect(b);
        } else if (b >= 0x30 && b <= 0x7E) {
            if (!ignore_) sink(Action{EscDispatch{intermediates_, static_cast<char>(b)}});
            state_ = State::Ground;
        } else if (b < 0x20) {
            detail::emit_control(sink, b);
        }
        break;

    case State::CsiEntry:
        if (b < 0x20) {
            detail::emit_control(sink, b);
        } else if (b >= 0x3C && b <= 0x3F) { // private marker
            private_marker_ = true;
            marker_ = static_cast<char>(b);
            state_ = State::CsiParam;
        } else if ((b >= 0x30 && b <= 0x39) || b == ';') {
            state_ = State::CsiParam;
            step(b, sink); // reprocess as a param byte
        } else if (b >= 0x20 && b <= 0x2F) {
            collect(b);
            state_ = ignore_ ? State::CsiIgnore : State::CsiIntermediate;
        } else if (b >= 0x40 && b <= 0x7E) {
            csi_dispatch(b, sink);
            state_ = State::Ground;
        } else if (b != 0x7F) { // ':' first, or a byte >= 0x80: malformed
            state_ = State::CsiIgnore;
        }
        break;

    case State::CsiParam:
        if (b < 0x20) {
            detail::emit_control(sink, b);
        } else if (b >= 0x30 && b <= 0x39) { // digit
            if (!param_started_) {
                params_.push_back(0);
                param_sub_.push_back(0);
                param_started_ = true;
            }
            param_digits_ = true;
            params_.back() = detail::param_digit(params_.back(), b, kParamMax);
        } else if (b == ';' || b == ':') {
            // Close the current param (default 0 if empty) and open a fresh
            // empty slot. ';' starts a new primary parameter; ':' opens a
            // SUB-parameter of the current one (SGR 4:3, 38:2:r:g:b).
            const std::uint8_t sub = (b == ':') ? 1 : 0;
            if (!param_started_) {
                params_.push_back(0);
                param_sub_.push_back(0);
            }
            if (!param_digits_ && params_.size() <= 32) param_omit_ |= 1u << (params_.size() - 1);
            param_digits_ = false;
            params_.push_back(0);
            param_sub_.push_back(sub);
            param_started_ = true; // the freshly-opened slot counts as started
        } else if (b >= 0x20 && b <= 0x2F) {
            collect(b);
            state_ = ignore_ ? State::CsiIgnore : State::CsiIntermediate;
        } else if (b >= 0x40 && b <= 0x7E) {
            csi_dispatch(b, sink);
            state_ = State::Ground;
        } else if (b != 0x7F) { // a marker after params, or a byte >= 0x80
            state_ = State::CsiIgnore;
        }
        break;

    case State::CsiIntermediate:
        if (b < 0x20) {
            detail::emit_control(sink, b);
        } else if (b >= 0x20 && b <= 0x2F) {
            collect(b);
            if (ignore_) state_ = State::CsiIgnore;
        } else if (b >= 0x40 && b <= 0x7E) {
            csi_dispatch(b, sink);
            state_ = State::Ground;
        } else if (b != 0x7F) {
            state_ = State::CsiIgnore;
        }
        break;

    case State::CsiIgnore:
        // read to the final byte; C0s still act (Williams' csi_ignore)
        if (b < 0x20) {
            detail::emit_control(sink, b);
        } else if (b >= 0x40 && b <= 0x7E) {
            state_ = State::Ground;
        }
        break;

    case State::DcsEntry:
        // Params, markers, intermediates and the final byte that selects the
        // DCS kind ("+q" XTGETTCAP, "$q" DECRQSS, "0;1q" sixel) make the
        // prefix; everything after the final is the payload.
        if (b >= 0x20 && b <= 0x3F) {
            if (dcs_prefix_.size() < kMaxDcsPrefix) dcs_prefix_.push_back(static_cast<char>(b));
            else begin_string(State::DcsIgnore);
        } else if (b >= 0x40 && b <= 0x7E) {
            dcs_prefix_.push_back(static_cast<char>(b));
            begin_string(State::DcsPassthrough);
        } else if (b == 0x9C) { // 8-bit ST before the final: nothing to dispatch
            state_ = State::Ground;
        } else if (b >= 0x80) {
            begin_string(State::DcsIgnore);
        }
        // C0 and DEL: ignored
        break;

    case State::OscString:
    case State::DcsPassthrough:
    case State::DcsIgnore:
    case State::ApcString:
    case State::SosPmString:
        break; // handled by string_byte above
    }
}

template <typename Sink>
const std::uint8_t *Parser::csi_fast(const std::uint8_t *p, const std::uint8_t *end, Sink &sink) {
    // p points at ESC. The shape: ESC '[' [<=>?]? ( [0-9:;] )* [@-~]
    if (end - p < 3 || p[1] != '[') return nullptr;
    const std::uint8_t *q = p + 2;
    char marker = 0;
    if (*q >= 0x3C && *q <= 0x3F) marker = static_cast<char>(*q++);
    else if (*q == ':') return nullptr;   // ':' straight after CSI: the sequence is ignored (state machine)
    params_.clear();
    param_sub_.clear();
    param_omit_ = 0;
    bool started = false, digits = false;
    int cur = 0;
    std::uint8_t sub = 0;
    for (; q < end; ++q) {
        const std::uint8_t b = *q;
        if (b >= '0' && b <= '9') {
            cur = detail::param_digit(cur, b, kParamMax);
            started = digits = true;
        } else if (b == ';' || b == ':') {
            params_.push_back(cur);
            param_sub_.push_back(sub);
            if (!digits && params_.size() <= 32) param_omit_ |= 1u << (params_.size() - 1);
            digits = false;
            sub = b == ':' ? 1 : 0;
            cur = 0;
            started = true;
        } else if (b >= 0x40 && b <= 0x7E) {
            if (started) {
                params_.push_back(cur);
                param_sub_.push_back(sub);
                if (!digits && params_.size() <= 32) param_omit_ |= 1u << (params_.size() - 1);
            }
            intermediates_.clear();
            CsiDispatch d;
            d.params = params_.span();
            d.sub = param_sub_.span();
            d.omitted = param_omit_;
            d.intermediates = intermediates_;
            d.final = static_cast<char>(b);
            d.private_marker = marker != 0;
            d.marker = marker;
            sink(Action{d});
            state_ = State::Ground;
            return q + 1;
        } else {
            return nullptr;   // intermediates, controls, DEL, a nested ESC: the full machine
        }
    }
    return nullptr;   // split across buffers: the state machine carries it over
}

template <typename Sink>
void Parser::feed(std::span<const char> bytes, Sink &&sink) {
    const auto *p = reinterpret_cast<const std::uint8_t *>(bytes.data());
    const auto *const end = p + bytes.size();
    while (p < end) {
        // Ground-state fast path: the overwhelmingly common case is a run of
        // ordinary printable bytes (plain text, and the ASCII inside escape-
        // heavy output). When we're in Ground with no partial UTF-8 sequence,
        // scan the whole printable-ASCII run at once and emit it directly,
        // skipping the per-byte ESC guard + state switch of step(). Anything
        // else (control, ESC, or a UTF-8 lead byte >= 0x80) drops back to the
        // full state machine for a single byte, then we resume scanning.
        if (state_ == State::Ground && utf8_remaining_ == 0) {
            const std::uint8_t *run = p;
            // SIMD: skip to the first non-printable-ASCII byte in one sweep
            // (16 bytes/iter on NEON/SSE2) instead of a byte-at-a-time loop.
            p += printable_ascii_run(p, static_cast<std::size_t>(end - p));
            if (run != p) {
                // Emit the whole run as one action — the screen writes it in a
                // tight loop without per-char variant/visit/apply overhead.
                detail::emit_run(sink, std::string_view{reinterpret_cast<const char *>(run),
                                                        static_cast<std::size_t>(p - run)});
            }
            if (p == end) break;
            // A C0 control in Ground (CR, LF, BS, HT; CAN and SUB too, with
            // nothing to cancel here -- not ESC, which starts a sequence): no
            // state change, straight to the sink. `yes` and every line of
            // output is run, CR, LF, run...
            if (*p < 0x20 && *p != 0x1B) {
                detail::emit_control(sink, *p++);
                continue;
            }
            // ESC [ ... final, whole in this buffer (SGR colours, cursor
            // moves): parse it in one pass here instead of a state-machine
            // step per byte. Anything unusual -- intermediates, a split
            // across buffers, a control inside -- falls through to step().
            if (*p == 0x1B) {
                if (const std::uint8_t *q = csi_fast(p, end, sink)) { p = q; continue; }
            }
            // UTF-8 text (CJK, box drawing, symbols): a run of whole scalars
            // in one pass, not a state-machine step and a Print per byte.
            if (*p >= 0xC2) {
                if (const std::uint8_t *q = utf8_fast(p, end, sink)) { p = q; continue; }
            }
        } else if (in_string() && !str_esc_) {
            // A string's payload (an image, a clipboard): up to the next byte
            // that could end it, in one sweep and one append.
            const std::size_t n = string_run(p, static_cast<std::size_t>(end - p), state_ == State::OscString);
            if (n > 0) {
                store_run(p, n);
                p += n;
                continue;
            }
        }
        step(*p++, sink);
    }
}

// Well-formed UTF-8 only (Unicode Table 3-7), the checks ground_byte makes:
// anything else -- ASCII, a stray continuation, an overlong or out-of-range
// lead, a surrogate, a C1 control sent as text, a sequence cut off by the
// buffer's end -- ends the run, and the state machine takes it from there
// (with its U+FFFD, or its carry-over to the next buffer).
template <typename Sink>
const std::uint8_t *Parser::utf8_fast(const std::uint8_t *p, const std::uint8_t *end, Sink &sink) {
    char32_t buf[512];
    std::size_t n = 0;
    bool any = false;
    while (p < end) {
        const std::uint8_t b = *p;
        char32_t cp;
        // The usual non-ASCII text (CJK, Hangul, box drawing, most symbols):
        // three bytes, checked and decoded from one 4-byte load.
        if constexpr (std::endian::native == std::endian::little) {
            if (b - 0xE0u < 0x10u && end - p >= 4) {
#if TOE_ISA_SSSE3_DISPATCH
                // a long run of them: four at a time
                if (end - p >= 16 && std::size(buf) - n >= 4 && toe::cpu_has_ssse3()) {
                    const std::size_t k = detail::utf8_3byte_ssse3(p, static_cast<std::size_t>(end - p), buf + n, std::size(buf) - n);
                    if (k > 0) {
                        p += 3 * k;
                        n += k;
                        if (n == std::size(buf)) {
                            detail::emit_text(sink, std::span<const char32_t>{buf, n});
                            n = 0;
                            any = true;
                        }
                        continue;
                    }
                }
#endif
                std::uint32_t v;
                std::memcpy(&v, p, sizeof v);
                if ((v & 0x00C0C000u) != 0x00808000u) break;   // not two continuations
                cp = ((v & 0x0Fu) << 12) | ((v >> 2) & 0xFC0u) | ((v >> 16) & 0x3Fu);
                if (cp < 0x800 || cp - 0xD800u < 0x800u) break;   // overlong, surrogate
                p += 3;
                buf[n++] = cp;
                if (n == std::size(buf)) {
                    detail::emit_text(sink, std::span<const char32_t>{buf, n});
                    n = 0;
                    any = true;
                }
                continue;
            }
        }
        if (b < 0xC2 || b > 0xF4) break;
        const auto left = end - p;
        if (b < 0xE0) {
            if (left < 2 || (p[1] & 0xC0) != 0x80) break;
            cp = (static_cast<char32_t>(b & 0x1F) << 6) | (p[1] & 0x3Fu);
            if (cp < 0xA0) break;   // a C1 control: ground_byte drops it
            p += 2;
        } else if (b < 0xF0) {
            if (left < 3 || (p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) break;
            if ((b == 0xE0 && p[1] < 0xA0) || (b == 0xED && p[1] >= 0xA0)) break;   // overlong, surrogate
            cp = (static_cast<char32_t>(b & 0x0F) << 12) | (static_cast<char32_t>(p[1] & 0x3F) << 6) | (p[2] & 0x3Fu);
            p += 3;
        } else {
            if (left < 4 || (p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 || (p[3] & 0xC0) != 0x80) break;
            if ((b == 0xF0 && p[1] < 0x90) || (b == 0xF4 && p[1] >= 0x90)) break;   // overlong, > U+10FFFF
            cp = (static_cast<char32_t>(b & 0x07) << 18) | (static_cast<char32_t>(p[1] & 0x3F) << 12) |
                 (static_cast<char32_t>(p[2] & 0x3F) << 6) | (p[3] & 0x3Fu);
            p += 4;
        }
        buf[n++] = cp;
        if (n == std::size(buf)) {
            detail::emit_text(sink, std::span<const char32_t>{buf, n});
            n = 0;
            any = true;
        }
    }
    if (n == 0) return any ? p : nullptr;
    detail::emit_text(sink, std::span<const char32_t>{buf, n});
    return p;
}

} // namespace toe::vt

#endif // TOE_VT_PARSER_INL
