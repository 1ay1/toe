# Conformance

What toe implements, how that was verified, and what it deliberately does not
do. The claims here are checked by the test suite and the two differential
harnesses in `tools/`; anything not verified is listed as not verified.

## How it's verified

Several independent methods, because asserting against my own reading of the
code only finds the bugs I already thought of.

**0. esctest2 — the xterm maintainer's conformance suite.**
[esctest2](https://github.com/ThomasDickey/esctest2) (Thomas Dickey's
fork of George Nachman's esctest) drives a terminal over its tty and reads
the screen back through DECRQCRA checksums and the terminal's own reports,
exactly as xterm is tested. `tools/toe_term` is a headless terminal: it runs
a program on a pty with toe as its terminal, so the suite runs against toe
unmodified.

```sh
git clone https://github.com/ThomasDickey/esctest2 /tmp/esctest2
cmake --build build --target toe_term
ESCTEST=/tmp/esctest2/esctest TOE_TERM=build/toe_term tools/esctest.sh
```

Target: current xterm (patch 400 behaviour), VT level 5, window ops on.

| | passed | failed | known xterm bugs |
|---|---:|---:|---:|
| before this work (upstream 688bd9f) | 297 | 308 | 35 |
| **now** | **601** | **2** | 37 |

The two remaining failures are deliberate: `DA_0` / `DA_NoParameter` require
DA1 to advertise a printer port (2), a locator (16) and ANSI text locator
(29), which toe doesn't have. Advertising them would violate the rule below
(toe must not lie to applications).

Every behaviour change in that jump was taken from xterm's source (patch 412:
`cursor.c`, `charproc.c`, `screen.c`, `misc.c`, `tabs.c`, `util.c`), not
from reading the tests; where xterm and a DEC manual disagree, xterm wins
and the comment says so.

**0b. XParseColor, bit for bit.** Colour specs in OSC 4/5/10–19 are parsed
by a port of Xlib's own code (`src/term/xcolor.cpp`): rgb.txt names, `#`
forms (with Xlib's shift-not-scale quirk), `rgb:`, `rgbi:`, and the Xcms
device-independent spaces CIEXYZ, CIEuvY, CIExyY, CIELab, CIELuv and TekHVC,
including TekHVC chroma clipping for out-of-gamut colours. Cross-checked
against the real `XParseColor` (via ctypes on libX11) over 2200 random specs
of every form: 0 mismatches.

**1. Differential testing against another implementation.**
`tools/conformance.py` feeds the same byte stream to toe (via
`tools/toe_dump`) and to [pyte](https://github.com/selectel/pyte), an
unrelated terminal emulator, then diffs the resulting grid.

```sh
python3 -m pip install pyte
c++ -std=c++23 -I include tools/toe_dump.cpp build/src/libtoe.a -o /tmp/toe_dump
tools/conformance.py /tmp/toe_dump
```

Disagreement is not automatically a toe bug — pyte has its own gaps — so every
mismatch is adjudicated by hand against xterm's `ctlseqs` and DEC STD 070, and
recorded in the harness with the reason. Current state: 51/71 agree, 20
adjudicated in toe's favour, **0 unexplained**. A new disagreement fails the
run, so a regression can't hide in known noise.

**2. Exhaustive testing against a reference decoder.**
`tools/utf8_conformance.py` checks the UTF-8 decoder against Python's codec
over **7482 byte sequences**: every 1- and 2-byte sequence, all 3-byte
sequences with plausible leads, the F0..F7 4-byte range, and Markus Kuhn's
published stress vectors. The comparison is exact, U+FFFD count included
(toe replaces each maximal ill-formed subpart, Unicode 3.9's recommended
practice, as Python does); the one deliberate difference, C1 controls
written as UTF-8 (dropped, as xterm does), is encoded in the harness.
Currently 0 mismatches.

**2b. Differential parsing against Alacritty's parser.**
`tools/vtdiff` feeds the same streams to toe's parser and to
[vte](https://github.com/alacritty/vte) 0.15 (Alacritty's, the closest
faithful implementation of Williams' DEC parser) and compares every action:
prints, executes, CSI/ESC dispatches with their parameters, OSC and DCS
strings. The streams come from a VT grammar -- every sequence kind -- with
the damage real streams carry: sequences cut short, C0s / ESC / CAN / SUB /
DEL inside them, strings abandoned, UTF-8 broken and interrupted. toe is fed
in random chunks.

```sh
python3 tools/vtdiff/run.py --n 400000     # needs cargo and a C++23 compiler
```

The few places toe differs on purpose (a cut OSC/DCS is never dispatched; a
raw C1 byte is U+FFFD in a UTF-8 terminal; APC exists; 8-bit ST inside a
string; DCS payload bytes >= 0x80 kept) are listed and normalised in the
harness, each with its reason. Current state: **310,519 streams compared, 0
differ**. Pointed at the parser as it was before this harness existed
(`--include`), it reports 12,240 of 15,500 differing -- the defects below.
It also found a bug in vte itself: a UTF-8 character split across two
`advance()` calls, followed by more text, loses the text after it
(`advance_partial_utf8` returns every valid byte it copied as consumed but
prints only the first character), so the harness feeds vte a byte at a time.

**2c. Differential screens against a real xterm.**
`tools/xtermdiff` checks the SCREEN where vtdiff checks the parser. It
generates random streams of the controls both implement -- cursor motion,
margins and origin mode, the pending wrap, erase / insert / delete,
scrolling, tabs, the alternate screens, DECSC/DECRC, rectangles, REP, wide
glyphs -- plays each on xterm 411 (headless, under a private Xvfb) and on
toe, and compares the cursor position report and every cell. The cells come
from each terminal's own account of its screen: one DECRQCRA per cell, with
the code point in the checksum (XTCHECKSUM 19). A differing case is
minimised to the tokens that still make it differ.

```sh
cmake --build build --target toe_xtrace
python3 tools/xtermdiff/run.py --n 5000 --no-shift   # needs xterm and Xvfb
```

Found and fixed with it: a full line of a wide glyph left the cursor on the
glyph's first half (xterm: the last column, as CSI 6n reports); DECAWM off
threw the Last Column Flag away (a line filled with it off wrapped one glyph
late when it came back on); REP repeated a character a control had come
between; DECSTR, IL and DL handled the pending wrap differently from xterm;
TAB from past the last tab stop of a double-width line; CSI 0 T scrolled
(it is xterm's mouse tracking); 1049 reset on the primary screen skipped the
cursor restore; a wide glyph with no room and no autowrap was drawn (xterm
lets the last glyph win the margin, and drops a wide one after a narrow one).

The differences left are xterm's own, listed in the harness and checked by
hand: its readback (DECRQCRA, and MC 0 printing) of a line a scroll brought
in disagrees with what it draws after ICH, DCH or ECH (`--no-shift` leaves
those out); rectangle corners left out under DECOM; and a wide glyph that
wraps for want of room, where toe blanks the last column (as Ghostty and
kitty, and so a resize can tell padding from text) and xterm keeps the old
cell -- counted apart. Current state, 50,000 cases at 20x6 and 9x4: about 1
in 2,000 differs, every one so far in xterm's behaviour above.

**2d. State where features meet.** `tests/screen_state_test.cpp` holds what
the reviews of the screen found between subsystems: DECSTBM and DECSLRM home
the cursor per DECOM and end a pending wrap; each screen buffer has its own
DEC line attributes, which move with their lines through every scroll, IL/DL
and region rotation and are reset by erases, DECALN, RIS, DECCOLM and
DECLRMM; combining marks survive scrolling, spilling into the line log and
resizes; the grid, history and arena sizes are bounded and checked. Each of
its checks failed on toe before the fix it records.

**2e. Coverage-guided fuzzing.** `tests/fuzz` has three libFuzzer targets,
built with `-DTOE_FUZZ=ON` (clang), everything instrumented and run under
ASan + UBSan with any UB fatal:

- `parser_fuzz` -- the actions are identical fed whole, at random cuts and a
  byte at a time (every fast path is exactly the state machine); nothing
  printed is a C1, a surrogate or out of range; params and caps hold; small
  string limits keep the oversize path in reach
- `screen_fuzz` -- the whole model driven by a script of output and resizes
  (1x1 included); after every step the invariants hold: cursor in range,
  rows the right width, and no half glyph -- every lead has its spacer and
  every spacer its lead
- `sequence_fuzz` -- the relay framing never gives a wrong length, however
  the stream is cut

```sh
cmake -S . -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DTOE_FUZZ=ON
cmake --build build-fuzz -j
build-fuzz/tests/screen_fuzz -dict=tests/fuzz/vt.dict -jobs=8 -workers=8 corpus/
```

Without libFuzzer the same targets build as replay binaries that ctest runs
over a generated corpus and over `tests/fuzz/regressions/` -- every input a
fuzzer ever broke toe with, kept so it stays fixed. Three 15-minute rounds
on 6-11 cores: the first two found the screen bugs below (a heap overflow
among them); the third, after the fixes, found nothing. The parser (~10M
executions) and the framing (~36M) never produced a crash.

**3. Sanitizers over adversarial input.**
A terminal parses bytes from an untrusted child, so an out-of-bounds cell
write is a security bug. `tests/fuzz_test.cpp` drives the model with random
bytes, escape-biased random bytes, and 20 adversarial shapes (5000 CSI
parameters, 200 KB OSC/DCS/APC strings, unterminated strings, ESC/CSI storms,
out-of-range margins and rectangles, margin-confined edits, 5000 combining
marks), each fed both in one chunk and byte-at-a-time, plus randomised resize,
boundary-straddling reflow, wide glyphs across a rewrap, and a 1×1 terminal.

After every step it re-checks the model's invariants — cursor in range, rows
the right width, and every double-width glyph still paired with its spacer.
That last one is what caught three separate reflow bugs that no crash would
have revealed.

```sh
cmake -S . -B build-san -DCMAKE_BUILD_TYPE=Debug -DTOE_SANITIZE=ON
cmake --build build-san -j && ctest --test-dir build-san
```

The whole suite (20 binaries) and the full esctest2 run pass under
AddressSanitizer + UndefinedBehaviorSanitizer.

**4. Coverage-guided probing.**
Untested code is where bugs live, so `gcov` was used to find what the
assertions never execute, and each dead region was then probed by hand against
the spec. That is how the left/right-margin and rectangle-attribute bugs were
found: those paths had **zero** test coverage, and every one of them was wrong.

```sh
cmake -S . -B build-cov -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_CXX_FLAGS="--coverage -O0" -DCMAKE_EXE_LINKER_FLAGS="--coverage"
cmake --build build-cov -j && ctest --test-dir build-cov
cd build-cov/src/CMakeFiles/toe.dir/term && gcov *.gcno
```

Current line coverage: `sbquery.cpp` 98%, `graphics.cpp` 98%, `parser.inl` 97%,
`rowring.hpp` 97%, `update.cpp` 96%, `screen.cpp` 90%, `redact.cpp` 100%,
`palette.cpp` 100%.

## Implemented

### Parsing
Williams DEC state machine in a UTF-8 terminal (`include/toe/vt/parser.inl`):

- **Anywhere transitions** hold in every state: ESC starts a sequence
  (abandoning one in progress); CAN and SUB cancel it and are executed; C0
  controls inside a sequence are executed, also while one is being ignored;
  DEL is ignored.
- **UTF-8** is decoded per Unicode: overlongs, surrogates and > U+10FFFF are
  rejected, each maximal ill-formed subpart is one U+FFFD and the byte that
  ended it is read again. A character interrupted by a control, ESC, CAN or
  SUB becomes U+FFFD *before* the interruption acts -- its continuation can
  never be joined to it across another action (`C3 ESC[m A9` is not ©). A
  character split across reads still decodes. C1 controls written as UTF-8
  are dropped (xterm).
- **Strings** (OSC, DCS, APC, SOS, PM) end only at a terminator: BEL (OSC),
  ST as ESC \\, 8-bit ST 0x9C where it isn't a UTF-8 continuation (so Ü,
  C3 9C, in a title is text), or ST written as UTF-8 (C2 9C). Only then are
  they dispatched: ESC with anything else, CAN or SUB abandons the string,
  and that byte is read again as the start of what follows. Payloads never
  reach the grid.
- **Bounded**: parameters saturate at 65535 and past 64 are read and
  dropped; more than 2 intermediates or a DCS header over 32 bytes makes the
  sequence malformed (read to its end, ignored); an OSC past 8 MiB or a DCS /
  APC past 64 MiB (`Parser::set_limits`) is dropped -- its memory freed at
  once, the rest read to its terminator, never dispatched half -- and a big
  string's buffer is released when it ends.
- The relay framing (`toe/vt/sequence.hpp`) cuts streams where the parser
  does: the same terminators, 8-bit ST included.

### Cursor and editing
CUU CUD CUF CUB CNL CPL CHA CUP HVP HPA HPR VPA VPR CHT CBT HT HTS TBC ·
IND RI NEL · BS with reverse wrap (?45) and extended reverse wrap (?1045) ·
ICH DCH IL DL ECH EL ED · DECIC DECDC DECBI DECFI · REP · DECSC/DECRC and
SCOSC/SCORC (per buffer, with charsets, origin mode, protection and the
pending-wrap flag) · DECALN ·
scroll regions (DECSTBM) with left/right margins (DECSLRM under DECLRMM) ·
origin mode (DECOM, which also makes CPR and every rectangle op
margin-relative) · SU SD · rectangles: DECFRA DECERA DECSERA DECCRA DECCARA
DECRARA (with DECSACE stream/rectangle extent) DECRQCRA (DEC checksum,
xterm's XTCHECKSUM variants) · selective erase: DECSCA, SPA/EPA, DECSED,
DECSEL, DECSERA, with xterm's exact DEC-vs-ISO protection rules.

Edge rules that are tested rather than assumed: an inverted or single-line
DECSTBM is **ignored**, not clamped; CUU/CUD stop at the region edge when the
cursor starts inside it but are not trapped by it from outside; CUF/CUB are
bounded by the margins the same way; DECOM confines the cursor and homes it on
both set and reset; DECSTBM and DECSLRM both home to "column 1, line 1 of the
page" (the VT510 manual's wording for both).

Left/right margins follow xterm: text wraps at the right margin onto the left
margin, unless the cursor is already past the right margin (then it runs to
the screen edge). IND/LF/RI only scroll when the cursor is inside the column
margins. IL and DL do nothing with the cursor outside the column margins, and
shift only the margin columns otherwise.

### Text and colour
SGR including 256-colour and truecolour. Both wire forms of 38/48/58 are
handled: the legacy `38;2;R;G;B` and the ECMA-48 `38:2::R:G:B` that kitty,
Neovim and iTerm2 actually send, including the empty colour-space slot that
makes the colon form one parameter longer. Underline colour (58/59), underline
styles (4:1 single, 4:2 double, 4:3 curly, 4:4 dotted, 4:5 dashed, 21 double),
bold/faint/italic/blink/reverse/hidden/strike/overline · the 16/256 palette
with OSC 4/104 and OSC 10/11/12 dynamic colours · DEC line attributes (double
width/height) · the DEC line-drawing charset with G0/G1 designation and SO/SI.

A truncated extended colour (`38;2;1`, `38:2::1`, bare `38`) leaves the pen
alone rather than reading past the parameter list. The colon form's
colour-space slot is decided by counting the subparameters (`2:R:G:B` or
`2:CS:R:G:B`); a value out of range (`38;5;300`, `38;2;300;0;0`) makes xterm
ignore that colour, and toe too, while the rest of the SGR still applies.

### Modes
ANSI: KAM IRM SRM LNM. DEC: DECCKM DECCOLM (with ?40 and DECNCSM) DECSCLM
DECSCNM DECOM DECAWM DECTCEM DECNKM DECBKM DECLRMM, curses fix (?41),
reverse wrap (?45, ?1045), alternate screen with xterm's exact 47/1047/1048/
1049 semantics and titeInhibit (?1046), mouse (9, 1000, 1002, 1003) with
UTF-8/SGR/urxvt/SGR-pixel encodings (1005/1006/1015/1016), focus (1004),
alternate scroll (1007), bracketed paste (2004), synchronized output (2026),
grapheme clustering reported (2027), colour-scheme reports (2031), in-band
resize (2048) · DECSCL conformance levels 1–5 (lower levels refuse VT420
controls) · XTSAVE/XTRESTORE · XTPUSHSGR/XTPOPSGR · DECSTR and RIS exactly as
xterm's ReallyReset.

### Queries
DA1 DA2 DA3 DECID · DSR/DECDSR (5, 6 incl. DECXCPR, 15, 25, 26, 55, 56, 62,
63, 75, 85, 996) · DECRQM for every ANSI and DEC mode xterm knows ·
DECRQSS (SGR, DECSTBM, DECSLRM, DECSCUSR, DECSCA, DECSCL, DECSLPP, DECSCPP,
DECSNLS, DECSACE, DECSASD, DECSSDT) · XTREPORTSGR · XTVERSION · XTGETTCAP ·
XTWINOPS 1–23 (state, position, sizes, title/icon reports and the title
stack, resize requests as `ResizePty{requested}` and window requests as
`WindowOp` effects) · title modes (hex set/query) · OSC 52 set and query.

Capability reporting is held to a rule: **toe must not lie to applications.**
Everything DA1 advertises is implemented, every mode in the DECRQM switch is
backed by real state, an unknown mode reports "not recognised" (0) rather than
"reset" (2), an unknown XTGETTCAP capability gets an explicit invalid reply
rather than silence, and OSC 4/10/11/12 colour queries report the palette
**currently in effect** rather than the built-in defaults.
`tests/caps_test.cpp` enforces all of it, because the failure mode is
invisible — an app silently falls back to a worse path. DECRQM reporting 2026
as unrecognised while synchronized output worked, and colour queries returning
the default for a slot the app had just set, were both exactly this bug.

Colour control is xterm's whole set: OSC 4 (palette, 256+n for specials),
OSC 5 (special colours), OSC 10–19 (all ten dynamic colours, with xterm's
chaining of extra specs to the next number), OSC 104/105/110–119 resets.
Resets and RIS restore the embedder's configured scheme
(`Screen::set_base_palette`: 16 ANSI colours, fg/bg, optional cursor and
selection colours), not toe's built-ins; slots 16–255 restore to xterm's
cube and grey ramp.
Replies use the terminator the query used (BEL or ST). Specs parse exactly
as XParseColor (see above). A malformed spec ends the list, as in xterm.

### Unicode
UTF-8 validated per Unicode Table 3-7: overlong encodings, surrogates and
anything above U+10FFFF become U+FFFD. Display widths come from a generated
Unicode Character Database table (not locale-dependent libc `wcwidth`). Wide
glyphs occupy a lead cell plus a zero-width spacer, kept consistent when
either half is overwritten, and wrap rather than truncate at the right edge.
That pair also survives a rewrap: reflow never splits a glyph across rows,
never orphans a lead, and never loses one. Soft-wrap reflow preserves a
logical line even when it STRADDLES the scrollback boundary (part in history,
part in the live grid), so widening rejoins the whole line instead of
rewrapping the two halves separately.
Combining marks attach to their base cell (`Screen::marks_of`) and survive
text extraction. A multi-byte character split across `feed_output` calls
decodes correctly — the partial sequence stays pending, as streaming requires.

toe does **not** normalise text. `"e" + U+0301` stays decomposed, because a
terminal must not alter what the application sent.

### Beyond the VT spec
OSC 8 hyperlinks · OSC 7 working directory · OSC 133 shell integration with
command blocks (text, output, cwd, exit code, duration, row span) · sixel and
kitty graphics protocol handling · scrollback search · Unicode-aware selection
· a secret redactor for transcript capture.

The DEC 2034 agent read-out emits JSON that is valid per RFC 8259 for *any*
cell content: a command containing `","evil":"` cannot inject a field, and
malformed UTF-8 from the child becomes U+FFFD rather than producing a document
strict parsers reject. Queries require the session token issued by `CSI ?2034h`.

Kitty animation timing is reportable as well as correct: an animation that has
not yet been ticked reports a due deadline rather than "idle", and each frame
is scheduled from the deadline it passed rather than from the current time, so
ticking late does not stretch the loop.

## Not implemented

Deliberate, with reasons:

- **Image decoding.** The graphics protocols are handled, but decompressing a
  PNG is codec work, not terminal work. Raw RGB/RGBA works; PNG needs a host
  decoder via `set_png_decoder`.
- **8-bit C1 controls** (0x80–0x9F as CSI/OSC/DCS). In UTF-8 mode xterm
  ignores C1 controls whether they arrive as raw bytes (invalid UTF-8, so
  U+FFFD) or UTF-8-encoded (U+0080–U+009F, silently dropped), and toe does
  the same; S8C1T is not supported. esctest's `*_8bit` tests are expected
  failures for xterm in this configuration too.
- **Printer, locator, UDKs** (DA1 2, 16, 29; DECUDK; DECELR). Not reported.
- **VT52 compatibility mode.**
- **National replacement character sets** (only ASCII and DEC line drawing are
  designated).
- **Double-width/height line rendering.** The line attributes are tracked and
  reported; drawing them larger is the host's business.
- **Blink, cursor shape and cursor colour as pixels.** Tracked as state and
  exposed; a terminal library does not own timing or drawing.

## Not independently verified

Honest gaps in the *verification*, not necessarily in the code:

- **No `vttest` run.** vttest checks by eye; esctest2 (above) is its
  machine-checkable counterpart and covers most of the same ground.
- **Sixel and kitty graphics** are covered for protocol bookkeeping (store,
  place, replace, refuse, delete, animate) and robustness, but the decoded
  pixel output is not diffed against a reference implementation.
- **Mouse event encoding** is covered for mode tracking, not byte-for-byte
  against xterm for every button/modifier combination.
- **pyte is the only reference.** It has real gaps (no REP, CHT, CBT, SU, SD,
  alt screen; it crashes on 17 CSI parameters and normalises NFD to NFC), so
  agreement with it is weaker evidence than agreement with xterm would be.

## Bugs this process found

Recorded because they're the argument for testing this way rather than reading
the code and declaring it correct:

| Bug | Found by |
|---|---|
| UTF-8 accepted overlongs, surrogates and >U+10FFFF | Python codec oracle |
| A malformed sequence consumed the following good character | Python codec oracle |
| Combining marks were silently dropped | pyte differential |
| DECRQM reported implemented modes as unrecognised | capability audit |
| Signed overflow on digit accumulation (8 sites) | UBSan + fuzz |
| DECOM accepted and then ignored entirely | hand probe past pyte's gaps |
| CUU/CUD/CUF/CUB ignored the scroll region and margins | region test |
| SGR `38:2::R:G:B` read the colour one parameter early | hand probe of colon forms |
| SGR `58:2::R:G:B` ignored, so undercurl colours did nothing | hand probe of colon forms |
| Left/right margins clipped writes that started outside them | coverage-guided probe |
| IL/DL moved whole rows instead of just the margin columns | coverage-guided probe |
| DECSLRM homed to the margin corner, not the page origin | VT510 manual |
| DECCARA with SGR 0 SET every attribute instead of clearing | coverage-guided probe |
| Agent JSON passed invalid UTF-8 through, so strict parsers rejected the whole document | JSON-parser oracle |
| Agent JSON silently DROPPED DEL, losing a byte from the transcript | JSON-parser oracle |
| An unticked animation reported deadline 0 ("idle"), so a host polling it never started the animation | coverage-guided probe |
| Animation frames were scheduled from now_ms, so late ticks permanently stretched the loop | coverage-guided probe |
| Reflow split a logical line at the scrollback boundary, so widening never rejoined it | coverage-guided probe |
| A wide glyph's forced early wrap never marked the row soft-wrapped, injecting a blank per row on every rewrap | fuzz invariant |
| Reflow could put a wide lead in the last column with its spacer on the next row | fuzz invariant |
| Trimming a trailing blank could orphan a wide lead | fuzz invariant |
| OSC 4/10/11/12 queries answered from the built-in defaults, so an app that set a colour and read it back saw its own write vanish | round-trip invariant |
| OSC 104 and RIS reset slots 0–15 to toe's built-in colours instead of the embedder's scheme; an unset OSC 12/17/19 query ignored a configured cursor/selection colour | hand probe (light theme) |
| SGR `38:2:R:G:B;1` (colon, no colour-space slot, more parameters after) read G:B:1 as the colour | code audit |
| SGR `38;5;300` and `38;2;300;0;0` wrapped to another colour (xterm ignores the colour) | code audit |
| The colour edit log grew by one entry per OSC colour sequence, without bound | code audit |
| DA3 silently dropped (an app can block on it) | capability audit |
| RIS never cleared the hyperlink table | code audit during the above |
| HPA, HPR, VPR, DECCRA, DECIC, DECDC, DECSED, DECSEL, DECSERA, DECSCA, SPA/EPA, DECSACE, XTREPORTSGR, XTSAVE/XTRESTORE, DECSCL levels, title stack, IRM, LNM, reverse wrap, SOS/PM: not implemented at all | esctest2 |
| CPR ignored DECOM (reported absolute, not margin-relative) | esctest2 |
| DECRQSS for DECSCUSR never matched (looked for `q`, request is ` q`) | esctest2 |
| DECCRA read the page parameter as the destination's bottom row | esctest2 |
| ED 3 erased the visible screen as well as the scrollback | zero e2e test |
| DECSTR didn't save the cursor at home; DECRC restored autowrap (xterm doesn't) | esctest2 |
| Entering the alternate screen moved the cursor and reset the margins | esctest2 |
| SOS/PM strings were printed as text (`ESC X xyz ST` drew "xyz") | esctest2 |
| C1 controls sent as UTF-8 (U+0080–U+009F) were printed | esctest2 8-bit tests |
| OSC replies always ended in ST, even for a BEL-terminated query | esctest2 |
| reflow_oracle golden was recorded on another stdlib (`std::uniform_int_distribution` output is implementation-defined), so the test failed on Linux from the commit that added it | bisect |
| A UTF-8 character survived a control or a whole escape sequence and joined the byte after it (`C3 ESC[m A9` printed ©; `C3 LF A9` printed LF then ©) | external review; vtdiff |
| CAN/SUB inside a CSI executed but didn't cancel it: `CSI 1;2 CAN 3m` read as `CSI 1;23m` | vtdiff |
| DEL inside a CSI aborted the sequence (it is ignored) | vtdiff |
| C0 controls inside an ignored CSI were swallowed | vtdiff |
| ESC + anything but `\\` inside a DCS or APC swallowed that byte (`ESC P … ESC [31m` printed `31m`) | parser_hardening test |
| 8-bit ST never ended an OSC (everything after it went into the title) | external review |
| A raw 0x9C ended a DCS/APC even as a UTF-8 continuation: a DCS carrying Ü was cut, its tail printed as text | parser_hardening test |
| OSC, DCS and APC payloads, the DCS prefix and the intermediates grew without bound | external review |
| Parameters were capped only after passing 65535 (`99999999` read as 99999) | vtdiff |
| A rejected second UTF-8 byte was swallowed with the lead (one U+FFFD for two maximal subparts) | utf8_conformance, exact |
| **Heap buffer overflow**: a wide glyph on a one-column line wrapped to the same column and wrote its spacer past the end of the row | screen_fuzz + ASan |
| A grid one column wide can't hold a wide glyph, and reflow through it lost cells; the grid is now never narrower than 2 columns (Alacritty's MIN_COLUMNS) | screen_fuzz invariant |
| EL / ED / ECH starting or ending inside a wide glyph left its other half (the fast, unprotected path) | screen_fuzz invariant |
| ICH / DCH could split a wide glyph, leaving a lone lead or spacer | screen_fuzz invariant |
| A wide glyph wrapping from the cursor on a spacer blanked the spacer and orphaned its lead | screen_fuzz invariant |
| One ASCII character written over a wide glyph's lead by the single-character fast path (after malformed UTF-8) orphaned its spacer | screen_fuzz invariant |
| Margin-confined scrolls, IL/DL, DECCRA and DECERA split a wide glyph straddling the box's edge; DECERA's edge cleanup could half-erase a protected glyph | screen_fuzz invariant |
| reflow_oracle's digest depended on the compiler: two RNG draws as operands of one `+` chain are unsequenced, and gcc and clang drew them in opposite orders | clang + sanitizer build |
| DECSTBM homed the cursor to the page under DECOM (home is the region's corner) and kept a pending wrap; DECSLRM the same | external review; screen_state |
| The primary and alternate screens shared one array of DEC line attributes: a double-width line on one showed on the other | external review; screen_state |
| Line attributes stayed with the screen row, not the line: region scrolls, RI, IL and DL left them behind; erasing a line kept it double; DECLRMM, DECCOLM and the alternate screen's crop didn't reset or keep them | screen_state |
| A line made double width didn't bound text or TAB to its half: text ran on past the visible half | screen_state; xtermdiff |
| A Prepend character (U+0600, U+06DD) took no cell, so it joined the cluster BEFORE it instead of the one after (UAX #29 GB9b) | GraphemeBreakTest, through the screen |
| A resize of the alternate screen that dropped rows left its pictures where the rows had been | graphics_test |
| Lowering the scrollback cap kept pictures on the history it dropped | graphics_test |
| Sizes derived from the grid weren't bounded (any host size was accepted) and arena arithmetic could wrap on 32-bit | external review |
| A full line of a wide glyph left the cursor on its first half (CSI 6n reported it a column short) | xtermdiff |
| DECAWM off dropped the Last Column Flag; IL and DL kept it; DECSTR dropped it | xtermdiff |
| REP repeated a character a control had come between | xtermdiff |
| CSI 0 T scrolled down (xterm: highlight mouse tracking) | xtermdiff |
| 1049 reset on the primary screen didn't restore the cursor | xtermdiff |
| A wide glyph with no room and no autowrap overwrote the last column as a narrow one | xtermdiff |
| The alternate screen's crop to a narrower width (or back wider) left a wide glyph's lead without its spacer | screen_fuzz invariant |
