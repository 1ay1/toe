# Conformance

What toe implements, how that was verified, and what it deliberately does not
do. The claims here are checked by the test suite and the two differential
harnesses in `tools/`; anything not verified is listed as not verified.

## How it's verified

Five independent methods, because asserting against my own reading of the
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
published stress vectors. Currently 0 mismatches.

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
Williams DEC state machine. CAN/SUB abort a sequence; ESC mid-sequence
restarts it; C0 controls are executed mid-sequence rather than printed; DEL is
ignored; parameters saturate rather than overflow; OSC/DCS/APC/PM/SOS payloads
never reach the grid, terminated or not.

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
alone rather than reading past the parameter list.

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
