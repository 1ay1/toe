# The Tab Hosting Protocol (THP)

Draft 2. Status: proposal. Reference code: `toe/thp/thp.hpp` (the messages
and codec) and `toe/thp/inband.hpp` (the tty carrier), pure C++23 in toe.
Reference implementations: `hand keep` (host)
and hand (terminal).

THP lets the program that **keeps** terminal programs alive hand them to the
terminal that **shows** them. The terminal then shows them as its own tabs,
with its own scrollback, selection, search, splits, fonts and images. This
works on the same computer, over a local socket, and across ssh, mosh,
`docker exec` or a serial line, inside the tty you already have.

Today a multiplexer does both jobs. tmux, screen, zellij and zero each
re-implement a terminal inside your terminal. Every byte is emulated twice,
and you lose your terminal's scrollback, mouse, reflow and native tabs.
THP separates the two jobs:

```
   HOST                                       TERMINAL
   keeps programs alive                       shows them
   (owns ptys, survives disconnects)          (emulates VT, draws, takes input)
   tmux · zellij · zero · hand keep ·         hand · kitty · WezTerm · Ghostty ·
   any server you ssh into                    iTerm2 · Windows Terminal
              └──────────── THP ─────────────┘
```

A host needs **no VT emulator** to be conforming, so a minimal host is a few
hundred lines. A terminal already has one.

**What a tab survives.** Each row is a mechanism in this spec, not a
promise:

| what happens | what the user sees | how (§) |
|---|---|---|
| the terminal closes, crashes or updates | nothing: the tab is there next time, byte-exact | the host owns the pty; `attach(have)` resumes by offset (§6) |
| the network drops, the laptop sleeps, the IP changes | the tab says *reconnecting*; then it continues with no redraw | offsets on both hops (§6, §11); a dead link is noticed in seconds (§7.1) |
| keys typed as the link died | told exactly which never arrived; never typed late | `took` (§5.2) |
| a slow link and a program that floods | the program never waits for the network; the screen jumps to now | skip-ahead with a snapshot (§7) |
| the host's machine reboots | the tab comes back with its screen and history, a fresh shell in its folder | `restored` tabs (§6.1) |
| the terminal's machine reboots | remote tabs come back *running*, resumed by offset | a relay keeps its places and offsets on disk (§11) |
| the host itself is upgraded | nothing | in-place upgrade (§12.2) |
| two terminals want one tab | one shows it; the other is told and can take it back | one size owner, `error` 5 (§8) |
| a password prompt in a remote tab | the terminal knows input is secret | `mode` (§5.3) |
| port forwards, the ssh agent | they keep working through drops | channels on the link, not on ssh (§13) |

## 1. Words

- **Host**: holds programs on ptys and outlives any terminal.
- **Terminal**: shows tabs and sends input.
- **Tab**: one program on one pty. A host names its tabs with `u64` ids. A
  terminal may arrange several tabs as splits of one visual tab; that is
  presentation, not protocol (§9).
- **Offset**: the number of output bytes a tab has produced since it
  started. Every output byte has exactly one offset, and offsets never go
  back.
- **Snapshot**: bytes that rebuild a tab's screen as it was at an offset
  (§6).

## 2. Transports

THP is one framed message stream. It runs over either of two transports.

### 2.1 Direct

Any reliable, ordered, private byte stream: a unix socket, a named pipe, the
stdio of `ssh dev some-host-command`. Frames are sent as binary (§3).

A host SHOULD offer a stdio entry point, for example `hand keep --stdio`,
so a terminal can reach it with `ssh <dest> <command>`.

### 2.2 In-band

The frames travel **inside the tty** the terminal is already showing, as
APC strings. This lets `ssh dev`, typed in any tab, offer dev's tabs with no
second connection, no second login, and no daemon port.

```
host → terminal (output):  ESC _ thp ; <base64> ESC \
terminal → host (input):   ESC _ thp ; <key> ; <base64> ESC \
```

- `<base64>` is RFC 4648 §4 base64 (with padding) of one binary frame.
- A frame longer than 3072 bytes is split. Each part except the last uses
  `thp+` instead of `thp;`, and the receiver concatenates the payloads.
- `<key>` (input direction only) is the key the terminal issued in
  discovery (§4). The host MUST drop input frames that lack it. A paste can
  never forge one, because the key was never on screen.

Terminals that do not support THP ignore APC strings, which is the
behaviour ECMA-48 prescribes. Bytes outside frames, in either direction,
keep their ordinary meaning in the tab that carries the link.

In-band adds about 34 % overhead (base64 plus framing). An APC string can
only carry printable ASCII, so no encoding gets below about 22 %. ssh
compression (`-C`, off by default) wins most of it back. The overhead
matters little in practice: interactive output is small, bulk output is
capped by skip-ahead (§7), and a terminal SHOULD move to a direct
transport, which is binary, as soon as it can open one (§4.3). In-band is
meant as the bootstrap, and as the fallback where no second connection is
possible (`docker exec`, serial lines, one-time-password jump hosts).

### 2.3 Handoff (same machine)

On one machine the fastest link is no link: the host hands the terminal
the tab's **pty itself**, and the terminal reads and writes it as if it
had started the program. No byte of output or input crosses THP; the host
stays the program's owner, so the tab still outlives the terminal.

A host that can do this says `handoff=<kind>` in `hello`. A terminal asks
with `attach` flag `1` (`handoff`). The host then:

1. stops reading the pty, keeping in its ring what its last read took;
2. passes the OS objects below over the transport (they MUST cross only a
   local, same-user transport: a unix socket with `SCM_RIGHTS`, or a
   handle duplicated into the peer process on Windows);
3. sends `handoff` (after any `snapshot`), naming them.

| `kind` | `handles`, in order |
|---|---|
| `posix` | pty master, ring |
| `conpty` | input pipe (write), output pipe (overlapped read), the program's process, ring |

The **ring** is shared memory holding the tab's newest output by offset:
a 64-byte header (`magic:u64` = `"HNDRing1"` little-endian, `cap:u64`,
`end:u64`, `next:u64`, 32 bytes reserved), then `cap` bytes, the byte at
offset *o* at *o* mod `cap`. One process writes at a time: the host until
the handoff, the terminal after it. A writer stores `next` = new end,
copies, then stores `end` (release); a reader copies, then re-reads `next`
and discards its copy if `next - cap` passed its start.

After `handoff{from, at}` the terminal shows ring `[from, at)` first, then
what it reads from the pty, and appends **every byte it reads** to the
ring before showing it. So the host holds the newest output at all times
without reading it, and a terminal that dies mid-read loses at most one
read's worth.

While handed off, the terminal still sends `size`, `checkpoint`, `detach`,
`end` and `claim`; the host sends nothing it was not asked for except
`ended`. On `detach` -- or when the link drops -- the host reads the pty
again from the ring's end. A host MUST NOT hand one pty to two terminals:
it answers a second `attach{handoff}` with `error` 3 until the first lets go.

## 3. Frames

```
frame := len:u32  type:u8  tab:u64  body:byte[len - 9]
```

- All integers are little-endian.
- `tab` is 0 for frames that are not about a tab.
- `len` counts `type`, `tab` and the body. A receiver MUST reject
  `len < 9`, and MAY reject lengths above a limit it advertises (`max=` in
  caps; at least 1 MiB).

**Field types**

| type | encoding |
|---|---|
| `u8 u16 u32 u64 i32` | fixed width, little-endian |
| `str` | `n:u32` then `n` bytes of UTF-8 |
| `list<T>` | `n:u32` then `n` × `T`. A receiver MUST treat `n` above what the body can hold as damage (the list reads empty), and MAY do so above 65536: no list here is long |
| `pair` | `str str` |
| `rec` | `n:u32` then a record's fields in `n` bytes (`TabInfo`, `Port`, wherever they appear) |
| `bytes` | the rest of the body. Only ever the last field. |

**Evolution rules.** These rules are what keep versions additive.

1. A receiver **skips** a frame whose type it does not know.
2. New fields are only ever **appended** to a body. A receiver reads a
   missing trailing field as its zero value: 0, `""`, or an empty list.
3. A receiver ignores trailing bytes it does not understand.
4. Types `0x01–0x7f` belong to this spec. Types `0x80–0xff` are extensions,
   used only after both sides list that extension's name in `caps`.

Rules 2 and 3 hold for a record too, inside its own `n` bytes: a record
may gain fields like a body may, even as an element of a list.

A peer never refuses another peer for being newer. It only refuses one that
is older than a version it truly needs, and says so in an `error`.

## 4. Starting a link

### 4.1 Direct

Each side's first frame is `hello`. Nothing else may come first.

### 4.2 In-band discovery

1. The host asks, and follows the question with DA1, so terminals that do
   not support THP answer only DA1:

   ```
   host → tty:   ESC _ thp ? 1 ESC \   ESC [ c
   ```

2. A terminal that supports THP replies **before** its DA1 reply, on the
   input stream:

   ```
   terminal → host:   ESC _ thp ! 1 ; <key> ESC \
   ```

   `<key>` is at least 128 random bits as base64url, issued fresh for each
   question and valid only on that tab.

   If the host sees the DA1 reply first, the terminal does not support THP.
   The host then stays an ordinary program, or a classic multiplexer.

3. The host sends `hello` (in-band). The terminal now treats `thp;` frames
   on that tab as the link.
4. **Consent.** Before showing any tab from an in-band link, the terminal
   MUST ask the user, for example *dev has 3 tabs · Open*, unless the user
   has already allowed that place.

   Consent matters because any program you run can write APC strings. With
   the key, a `cat`'d file cannot pretend to be a host. Consent stops a
   program you did not mean to trust from filling your window with tabs.

### 4.3 Moving to direct

A host's `hello` MAY carry `direct=<command>` in caps, for example
`direct=hand keep --stdio`. A terminal that knows how it reached the host
(it ran `ssh dev` itself) MAY open `ssh dev <command>`, attach the same
tabs there with `have` set (§6), and send `bye` on the in-band link. Users
see nothing happen.

## 5. Messages

`T→H` is terminal to host, `H→T` is host to terminal, and `↔` is either
direction. Fields are listed in wire order. A `tab` column of "—" means the
frame's `tab` is 0.

| type | name | dir | tab | body |
|---|---|---|---|---|
| 0x01 | `hello` | ↔ | — | `version:u16` `who:str` `place:str` `caps:list<str>` |
| 0x02 | `tabs` | H→T | — | `list<TabInfo>`, the host's tabs, sent after `hello` and on every change |
| 0x03 | `open` | T→H | — | `req:u32` `cols:u16` `rows:u16` `cwd:str` `argv:list<str>` `env:list<pair>` `flags:u8` `place:str` |
| 0x04 | `opened` | H→T | new id, or 0 | `req:u32` `error:str` |
| 0x05 | `attach` | T→H | ✓ | `cols:u16` `rows:u16` `have:u64` `formats:list<str>` `flags:u8` (1: handoff, §2.3) |
| 0x06 | `snapshot` | H→T | ✓ | `at:u64` `format:str` `cols:u16` `rows:u16` `data:bytes` |
| 0x07 | `out` | H→T | ✓ | `data:bytes` |
| 0x08 | `in` | T→H | ✓ | `data:bytes` |
| 0x09 | `size` | T→H | ✓ | `cols:u16` `rows:u16` `px_w:u16` `px_h:u16` |
| 0x0a | `sized` | H→T | ✓ | `cols:u16` `rows:u16` `yours:u8` |
| 0x0b | `ack` | T→H | ✓ | `upto:u64` |
| 0x0c | `checkpoint` | T→H | ✓ | `at:u64` `format:str` `data:bytes` |
| 0x0d | `detach` | T→H | ✓ | — |
| 0x0e | `end` | T→H | ✓ | `how:u8` (0 hang up, 1 kill) |
| 0x0f | `ended` | H→T | ✓ | `code:i32` |
| 0x10 | `meta` | H→T | ✓ | `title:str` `cwd:str` `program:str` |
| 0x11 | `layout` | ↔ | — | `who:str` `data:bytes` |
| 0x12 | `claim` | T→H | ✓ | — |
| 0x13 | `handoff` | H→T | ✓ | `kind:str` `from:u64` `at:u64` `ring:u64` `pid:u32` `handles:list<u64>` (§2.3) |
| 0x14 | `ping` | ↔ | — | `id:u64` (§7.1) |
| 0x15 | `pong` | ↔ | — | `id:u64`, the ping's |
| 0x16 | `took` | H→T | ✓ | `upto:u64`: input taken for the tab since it started (§5.2) |
| 0x17 | `mode` | H→T | ✓ | `flags:u8`: 1 echo, 2 lines (canonical), 4 secret (§5.3) |
| 0x20 | `listen` | T→H | — | `lid:u32` `bind:str` |
| 0x21 | `listening` | H→T | — | `lid:u32` `where:str` `error:str` |
| 0x22 | `connect` | ↔ | — | `chan:u32` `lid:u32` `target:str` |
| 0x23 | `connected` | ↔ | — | `chan:u32` `error:str` |
| 0x24 | `data` | ↔ | — | `chan:u32` `data:bytes` |
| 0x25 | `credit` | ↔ | — | `chan:u32` `bytes:u32` |
| 0x26 | `shut` | ↔ | — | `chan:u32` `how:u8` (0 no more writes, 1 both ways) |
| 0x27 | `ports` | H→T | ✓ | `list<Port>` (programs in this tab that listen) |
| 0x7e | `error` | ↔ | ✓ or — | `code:u32` `text:str` |
| 0x7f | `bye` | ↔ | — | — |

```
TabInfo := id:u64 title:str cwd:str program:str cols:u16 rows:u16 state:u8 at:u64 place:str
Port    := proto:u8 (0 tcp, 1 udp) port:u16 program:str
(each travels as a `rec`: its length first)
state   := 0 free | 1 shown elsewhere | 2 ended | 3 restored (§6.1)
open.flags := bit 0 ephemeral: end the tab when the link that opened it closes, unless claimed
```

**Field notes**

- `argv` empty means the host's default shell.
- `open.place` empty means the host itself. A relay (caps `relay`) opens
  the tab at that place instead, and answers with its own id for it. A
  terminal sets it only when the host lists `relay`.
- `env` is added on top of the host's own environment.
- `who` names the software, for example `hand 0.5.0`.
- `place` is how the host names its machine, for example `dev`. It is shown
  to the user.
- `caps` is a list of `name` or `name=value` entries:
  - `window=<bytes>`: the flow window (§7).
  - `max=<bytes>`: the largest frame accepted.
  - `snap=<format>,…`: snapshot formats, best first.
  - `checkpoint`: the host accepts `checkpoint` frames.
  - `direct=<command>`: §4.3.
  - `layout`: the host stores `layout` data.
  - `channels`: the host serves §13.
  - `agent=<path>`: the host's stable agent socket (§13.3); tabs it opens
    get `SSH_AUTH_SOCK` set to it.
  - `instance=<token>`: names this run of the host. Tab ids and offsets
    mean something only within one instance, so a terminal that reconnects
    and finds a new instance knows the old tabs are gone (the machine
    rebooted), rather than mistaking new tabs for old ones. The one
    exception is a tab the new instance lists as `restored` (§6.1): it
    keeps its id, and its offsets start again from its snapshot.
  - `relay`: the host relays other places (§11) and honours `open.place`.
  - `ping`: the side answers `ping` (§7.1). Never send `ping` to a peer
    that does not list it.
  - `restore`: the host keeps tabs across its own restart (§6.1).
  - `x-<vendor>-<name>`: extensions.

### 5.1 A tab's life, as types

Each tab, per link, is in exactly one state. Only the listed frames are
legal in each state. A frame that is not legal is dropped, and an `error`
MAY be sent.

```
  Restored ── attach ──┐      (the host starts the program again, §6.1)
            open/opened ─┤            ┌─ ended ──► Gone(code)
                         ▼            │
  Listed ── attach ──► Shown(at) ─────┤
     ▲                  │  out  in  size  sized  ack  checkpoint  meta  took  mode
     └──── detach ──────┘
                        └─ end ──► (host hangs up) ──► ended ──► Gone
```

- `Restored`: listed with state 3. Its program is gone, its screen is not.
  `end` discards it.
- `Listed`: the tab is in `tabs`, and no `out` flows for it on this link.
- `Shown(at)`: the host sends `snapshot(at)` (if needed), then `out` frames
  whose bytes continue from offset `at`, with no gap or overlap. This holds
  until `detach`, `ended`, or the link closes.
- `Gone`: terminal. The id is never reused by that host.

Closing a link, through `bye` or a crash, detaches every tab shown on it.
**It never ends them.** The only things that end a tab are `end`, or the
program exiting.

A tab that ends while a link shows it is listed as ended (state 2) until
that link has been sent `ended`. One that ends while nobody shows it MAY
leave `tabs` at once; a host that tells its user such endings itself (a
desktop notification) SHOULD.

### 5.2 Keys that never arrived

Output is counted by offsets, so a reconnect resumes it exactly. Input
needs the same, the other way: when a link dies, the keys in flight on it
are lost, and a terminal must not guess which.

- The host counts the input bytes it **took** for each tab (queued for the
  program, not merely received), from the tab's start. While a tab is
  handed off (§2.3) the terminal writes the pty itself and the count
  stands still.
- On every `attach`, before any `snapshot` or `out`, the host sends
  `took(upto)`. It MAY send it at other times too.
- A terminal remembers the input it sent on a tab since the last `took`.
  After a reattach, the bytes past the new `upto` never arrived.
- It MUST NOT send them again if they were typed more than **1 s** before
  the reattach: a late `rm` is worse than a lost one. It SHOULD tell the
  user how much did not arrive. It MAY send younger ones again (a link that
  came back at once).
- Keys typed while no link is up are never queued; the same rule applies.

### 5.3 Tty modes

The host owns the pty, so it can read what the terminal cannot see from
the byte stream: how the tty treats keys right now.

`mode(flags)`, sent after `attach` and whenever the flags change:

| bit | name | the pty's termios |
|---|---|---|
| 1 | echo | `ECHO` set: the tty echoes keys itself |
| 2 | lines | `ICANON` set: the tty edits a line before the program reads it |
| 4 | secret | `ICANON` set and `ECHO` clear: a password or passphrase is being read |

What a terminal may do with it:

- **secret**: show that typing is secret (a lock at the cursor), keep the
  keys out of any input history or recorder, and warn before pasting a
  multi-line clipboard into it.
- **echo + lines**: local echo is safe to predict (mosh-style), because the
  tty itself would echo the same characters; underline predictions until
  the real echo arrives.
- **neither**: a full-screen program reads keys one by one; never predict.

A host that cannot read its pty's modes (ConPTY) never sends `mode`.

## 6. Offsets, resume, snapshots

On `attach(have)`:

- **Resume:** if the host still holds the output from `have` onward, it
  MUST send `out` starting at `have` and no snapshot. This is a reconnect:
  exact, and with no redraw.
- **Otherwise** it sends `snapshot(at)` and then `out` from `at`.

A snapshot is identified by `format`:

- `vt` (REQUIRED): bytes that, fed to a terminal in its initial state of
  `cols × rows`, recreate the scrollback the host kept, the screen, the
  cursor, the modes, the title and the alternate screen. Any terminal can
  consume it, because it is just VT.
- Other formats, such as `x-toe-pack-1` (hand), are used only when both
  sides list them. The terminal lists what it reads in `attach.formats`,
  and the host picks the first one it can write.

**A host without an emulator** gets its snapshots from the terminal, so the
work is not duplicated:

- A terminal that sees `checkpoint` in the host's caps sends
  `checkpoint(at, format, data)` from time to time. Each one states that the
  screen at offset `at` is `data`.
- The host keeps the newest checkpoint plus all output after it, and serves
  `attach` from those.
- A host may discard output only when a checkpoint covers it, or, for hosts
  with an emulator, after folding it into that emulator.
- A host with neither SHOULD keep output from 0, MAY cap it, and then
  serves `vt` snapshots made of the bytes it kept. That is faithful only if
  nothing was dropped, and it says so with `error`.

**Recommended:** a terminal checkpoints when the unacknowledged history
since its last checkpoint passes ¼ of the host's `window`, when output has
been idle for 2 s, and before `detach` or `bye`.

### 6.1 Surviving the host's restart

Programs die with their machine. Their screens need not. A host that lists
`restore` keeps, on disk, what it needs to bring each live tab back: its
newest snapshot and the output after it, its size, title and **current**
folder (where the program is now, not where it started).

- It writes that often enough to lose little to a power cut (hand: every
  30 s while a tab prints, 2 s after a tab opens, ends or moves), and in
  full when asked to stop (`SIGTERM`, a session ending, a shutdown).
- A tab that ended, or that a terminal ended, is never brought back.
- After the restart, under its new `instance`, the host lists each kept tab
  with its old id and state `restored`.
- **Attaching a restored tab revives it**: the host starts the default
  shell in the tab's folder and serves a snapshot of the old screen, left
  off the alternate screen, its modes reset, and ending in one line that
  says the program was restarted. Offsets start from that snapshot. From
  then on it is an ordinary tab.
- `end` on a restored tab discards it.
- A host MAY drop restored tabs nobody attached after some days.

The file is the user's own: owner-only, in the user's state folder
(`$XDG_STATE_HOME`, `%LOCALAPPDATA%`, `~/Library/Application Support`), not
in a runtime folder a reboot clears. It holds what the screen held, so it
is no more secret than scrollback, and no less.

## 7. Flow

- A host MUST NOT have more than `window` bytes of `out` for a tab sent and
  not covered by an `ack`. The window is the terminal's caps `window=`
  value, 1 MiB if absent.
- A terminal acks after it has *processed* output, not merely received it.
- What a host does with output beyond the window is its own choice:
  - stop reading the pty, which throttles the program as a terminal would;
  - buffer it;
  - or **skip ahead** with a fresh snapshot, for slow links. A host SHOULD
    skip ahead rather than block a program because a network is slow.

### 7.1 Liveness

A reliable stream can stall without breaking: a suspended laptop, a NAT
that forgot the flow, a hung process at the far end of a relay. TCP
notices after minutes, ssh's keepalives notice only for their own hop.
`ping` notices end to end, in seconds:

- A side that lists `ping` answers each `ping` with `pong(id)` at once,
  ahead of queued output if it can.
- A side MAY ping a peer that lists `ping` when the link has been quiet
  for a while (hand: 5 s). A link that brings nothing at all for 3 pings'
  worth (hand: 15 s) is dead: close it and reconnect.
- The time from `ping` to `pong` is the link's round trip; a terminal can
  show it (*dev · 84 ms*) and use it to decide when to predict echo (§5.3).

## 8. Size

A tab has one size at a time.

- The most recent `size` from any link sets it.
- The host tells every link showing the tab with `sized(cols, rows, yours)`.
- A terminal that does not own the size shows the tab at the owner's size
  (cropped or padded), and SHOULD offer to take it over. It takes it over by
  sending `size`.
- A terminal SHOULD send `size` when the user types into the tab.

## 9. Layout

A host that lists `layout` stores one opaque blob for each `who`, and
returns it after `hello`. Terminals put their own arrangement in it: windows,
which tabs are split together, focus. Hosts never interpret it.

## 10. Security

- **Direct transports** inherit their channel's authentication. A local
  socket MUST be accessible only to its owner, for example a `0700`
  directory plus a peer uid check, or a pipe DACL listing the owner alone.
  A host MUST NOT listen on a network socket for THP.
- **In-band links:**
  - Input frames carry the discovery key (§2.2, §4.2).
  - The terminal MUST get consent (§4.2).
  - The terminal MUST NOT forward APC strings from pasted text (bracketed
    paste is not enough).
- **What a host may cause:** a host may cause a terminal to show output,
  and to send the user's input to the host's own tabs. It is never more
  powerful than a program running in that tty already is. A terminal MUST
  NOT, at a host's request, run local programs, open connections or files,
  read the clipboard, or act on another tab.
- **What a terminal may cause:** `open` runs programs on the host's machine.
  The host trusts its terminal exactly as much as the tty or channel it
  arrived on.

## 11. Nesting and relays

A terminal may itself be a host. hand's keeper, for example, relays dev's
tabs to the hand window.

- Ids are per link. A relay maps them.
- A relay lists each relayed tab with `TabInfo.place` set to where it runs
  (`dev`). Places compose with `/`: dev's keeper relaying pi gives `pi`,
  and the keeper on your machine relaying that tab gives `dev/pi`. A
  host's own tabs have place `""`.
- **Hop by hop.** A relay is a full host to its terminals. It keeps each
  relayed tab's output, offsets and checkpoints as it keeps its own, and it
  resumes its upstream link by the upstream's offsets (`attach.have`). So a
  terminal that reconnects to the relay needs no network at all, and a
  dropped upstream link costs no downstream redraw.
- **Resync.** When the upstream sends a `snapshot` in the middle of a
  stream (it skipped ahead, or could not resume), the relay passes it on as
  output: `ESC c`, `CSI 3 J`, then the snapshot's `vt` bytes. Downstream
  offsets stay contiguous; the screen is exact again from there.
- A relay does not forward `checkpoint` upstream. Its terminals' checkpoints
  cover its own copy; the upstream host covers its output itself (it has an
  emulator, or keeps output from 0). Screens do not cross the network twice.
- Keys typed while the upstream link is down are dropped, not queued: a
  late `rm` is worse than a lost one. Keys lost in flight are counted by
  the upstream's `took` (§5.2), which the relay checks on every reattach.
- **A relay that restarts** (its machine rebooted) loses only its links,
  never the upstream's programs. A relay that lists `restore` keeps, with
  each relayed tab's screen, how it reached the place and the upstream's
  `instance`, id and offset for the tab. After the restart it lists those
  tabs as live (not `restored`: their programs still run), reaches the
  places again, and reattaches with `have` set: the tabs continue where
  they were, with no redraw if the upstream still holds the output.
- **An upstream that restarted** (a new `instance`) has lost every tab the
  relay showed, except those it lists `restored`. The relay ends the
  others, and attaches each restored one afresh (no `have`); its snapshot
  arrives as a resync, so downstream the tab simply goes on, with a fresh
  shell below its old screen.

## 12. Conformance

| level | host | terminal |
|---|---|---|
| **1. Show** | `hello` `tabs` `attach` `out` `in` `size` `detach` `end` `ended`, `vt` snapshots | `hello`, show `Listed` tabs, attach, `in`, `size`, `end` |
| **2. Resume** | keep output and honour `have` | remember offsets and reattach with `have` |
| **3. Keep** | `checkpoint` in caps | send `checkpoint` |
| **4. Arrange** | `layout` | send and restore `layout` |
| **5. Survive** | `ping`, `took`, `restore` (§6.1) | `ping` and reconnect; check `took` after reattach (§5.2) |
| **In-band** | §4.2 discovery | §4.2, plus consent, plus key |

A minimal level 1+2+3 host has no emulator: it is ptys, a ring buffer per
tab, and this framing. `mode` (§5.3) is optional at every level.

`hand keep` (the reference host) meets levels 1–5. toe gives any host the
hard parts: the codec (`toe/thp/thp.hpp`, fuzzed in `tests/thp_test.cpp`),
and `vt` snapshots from a model (`toe/term/snapshot.hpp`, checked exact in
`tests/paint_test.cpp`).

### 12.1 A robust host

A host holds programs that someone cares about. These rules are informative,
but a host that breaks one can lose every tab it holds:

- **Isolate links.** A link that sends a bad frame, sends anything before
  `hello`, or stays silent past a deadline is closed. Closing it detaches its
  tabs (§5.1) and touches no other link. A failure while serving one link
  closes only that link.
- **Trust no size.** Clamp `cols`/`rows` to what a screen can be before
  allocating for them. Bound queued output per link, and drop a link that
  stops reading. Bound lists, layouts, links and tabs.
- **Never block on a program.** Queue input for a program that is not
  reading, and write it as the tty takes it. Read output only into space the
  host has, and leave the rest in the kernel: that is the throttle a terminal
  always was. Never drop uncovered output (§6).
- **Skip ahead, don't stall** (§7). A terminal far behind gets a fresh
  snapshot. A snapshot may arrive in the middle of a `Shown` stream: the
  terminal replaces its screen with it and continues from its `at`.
- **End cleanly.** `end` hangs up the program, then kills it after a grace
  period. Every program the host started is reaped.
- **Never trust shared memory for a bound** (§2.3 rings). Keep each ring's
  capacity in the process.
- **A relay trusts the host it reaches no more than a host trusts a
  terminal** (§11). That host is another machine's program: an older
  version, a broken one, or not a host at all. Cut and strip the names it
  sends (titles, folders, programs) before listing them. Cap the tabs it
  may have relayed. Take a snapshot only for a tab that is attached, and
  bound what waits for a tab. Give its `hello`, its `opened` and every
  other answer a deadline, and tell whoever waits when it passes. Drop it
  when it stops reading what it is sent. Drop an answer to a question
  that was never asked.

### 12.2 Upgrading a host in place

A host may replace its own binary without dropping a link. THP makes this
possible because a link's whole state is its socket, its offsets and the
bytes in flight. A decoder hands its unconsumed bytes over (`pending()`), and
an encoder's unsent queue is plain bytes. On POSIX, `hand keep` writes that
state, keeps every descriptor across `exec`, and becomes the new binary in
the same process. Terminals see no gap and no new `hello`. A host that does
this SHOULD first have the new binary read the state in a separate process,
and stay as it is if that fails. It MAY say so in `hello` with vendor caps.
`hand keep` sends `x-hand-pid`, `x-hand-gen` (the generation, +1 per
upgrade), `x-hand-since` and `x-hand-refused`.

## 13. Channels: forwards, proxies, agents

A remote tab should behave exactly like a local one, including the
network around it: the port forward to a dev server, the SOCKS proxy, the
ssh agent. In plain ssh these belong to one ssh process, so they die when
the network does, and a shell started before a reconnect keeps a dead
`SSH_AUTH_SOCK`. THP carries them on the **link** instead. A link can
reconnect while the listeners stay where they are, so after a reconnect
everything works as before.

Channels are byte streams multiplexed on the link. Each side picks its own
channel ids: the terminal uses even ids and the host odd ones, so they
never collide.

### 13.1 Forward (the terminal listens): `ssh -L`, `ssh -D`

- The terminal listens on its own machine.
- For each connection it accepts, it sends
  `connect(chan, lid = 0, target = "tcp:localhost:3000")`.
- The host connects to `target` on its machine, and replies
  `connected(chan, "")` or `connected(chan, error)`.
- After that, `data` flows both ways, and `shut` closes.

A SOCKS proxy (`-D`) works the same way: the terminal speaks SOCKS5
locally and sends each CONNECT as a `connect`.

### 13.2 Reverse (the host listens): `ssh -R`

- The terminal sends `listen(lid, bind = "tcp:127.0.0.1:9000")`.
- The host answers with `listening(lid, where, error)`.
- For each connection the host accepts, it sends `connect(chan, lid, "")`.
- The terminal connects to whatever local target *it* assigned to `lid`,
  and replies `connected`.

### 13.3 The agent

- The terminal sends `listen(lid, bind = "agent")`.
- The host makes one socket per user, at a path that **never changes**, and
  reports that path in `listening.where` and in caps (`agent=`). It sets
  `SSH_AUTH_SOCK` to that path in every tab it opens.
- Each connection to the socket becomes `connect(chan, lid)` to the
  terminal, which joins it to its own agent: `$SSH_AUTH_SOCK`, or
  `\\.\pipe\openssh-ssh-agent` on Windows.
- While no link is up, the host refuses connections at once, so ssh falls
  back to keys or a password without waiting.

Other agent-like sockets use the same mechanism, for example a gpg-agent
with `bind = "unix:/run/user/1000/gnupg/S.gpg-agent"`.

### 13.4 Ports, found for you

A host that knows which ports its tabs' programs listen on reports them
with `ports`. A terminal SHOULD offer to forward them in one click:
*dev:3000 · Open here*. That gives the same `localhost:3000` on both
machines.

### 13.5 Flow and rules

- **Flow:** each side may send 256 KiB of `data` per channel ahead of the
  `credit` the other side returns.
- **A dropped link:** channels are TCP-like connections, so open channels
  end when the link drops. Listeners stay up on both sides. After the link
  is back, new connections work again.
- **Who may ask for what:**
  - A host may only `connect` on a listener the terminal asked for, and it
    never names the target. The terminal alone decides what is reached on
    its own machine (§10).
  - A host MAY refuse targets in a terminal's `connect` (for example
    anything except loopback) and says so in `connected.error`.

## 14. Why not …

- **tmux control mode (`-CC`):**
  - It is tmux's own protocol, so it speaks only tmux's windows and panes.
  - Output is octal-escaped text, which is up to 4× larger for binary data.
  - It has no offsets, so it cannot resume.
  - It has no snapshot formats and no direct transport.
  - It has only one real terminal client.

  THP is what `-CC` would be as a standard.
- **WezTerm's mux, zero's protocol:** both are good, but they belong to one
  program. Each runs an emulator on both sides and is versioned by matching
  builds.
- **mosh:** it predicts and syncs a single screen. It is great over bad
  networks, but it has no tabs and no scrollback, and it is not an
  interface between a host and a terminal. A THP host can skip ahead (§7)
  in mosh's spirit, and `mode` (§5.3) tells a terminal exactly when
  mosh-style prediction is safe, where mosh has to guess.
- **Eternal Terminal:** it resumes one byte stream both ways after a drop,
  like THP's offsets, but it is one shell per connection with its own
  server and port, no tabs, no snapshots, and it re-sends keys however old
  they are.
- **tmux-resurrect, zellij's session resurrection:** they bring back
  layouts, folders and commands after a reboot, and at most the visible
  text. THP's `restored` tabs (§6.1) bring back the whole screen and
  history as they were (colours, pictures, marks), and a relay brings
  remote tabs back still running.
- **Session restore in Windows Terminal or iTerm2:** it brings back text,
  not the running programs.

| | tmux / zellij | mosh | ET | WezTerm mux | THP |
|---|---|---|---|---|---|
| one parser per byte (the terminal's own scrollback, selection) | no | no | yes | no | yes |
| exact resume by offset, no redraw | no | screen only | yes | no | yes |
| keys lost in flight are known, never typed late | no | n/a | re-sent | no | yes (§5.2) |
| dead link noticed end to end | no | yes | yes | — | yes (§7.1) |
| slow link never stalls the program | no | yes | no | no | yes (§7) |
| screens survive a reboot | text, with a plugin | no | no | no | yes (§6.1) |
| remote programs survive the client's reboot | yes (attach by hand) | no | no | yes | yes, by themselves (§11) |
| forwards and agent survive a drop | no | no | no | no | yes (§13) |
| open standard, any host and terminal | no | no | no | no | yes |

## Appendix A. Example: `ssh dev`, then dev's tabs open locally

```
you type     ssh dev                       (in a hand tab)
dev's shell  runs its THP host's hook:     ESC _ thp ? 1 ESC \  ESC [ c
hand         replies (input):              ESC _ thp ! 1 ; k3J9…Qa ESC \   ESC [ ? 62 ; … c
host         ESC _ thp ; <hello{1, "hand 0.5", "dev", [checkpoint, window=1048576, direct=hand keep --stdio]}> ESC \
host         ESC _ thp ; <tabs[{7,"vim",…},{9,"cargo watch",…}]> ESC \
hand         chip on the tab:              dev has 2 tabs · Open
you click    Open
hand         ESC _ thp ; k3J9…Qa ; <attach tab=7 {120,40, have=~0, [x-toe-pack-1, vt]}> ESC \  (and tab 9)
host         snapshot(7, at=48213, x-toe-pack-1) out(7, …)  ...
             the two tabs appear next to yours, marked "dev"
later        hand opens `ssh dev hand keep --stdio` and moves both tabs there with have=<offsets>
```

## Appendix B. Test vectors

`hello{version=1, who="a", place="b", caps=[]}` with tab 0 encodes as:

```
19 00 00 00  01  00 00 00 00 00 00 00 00  01 00  01 00 00 00 61  01 00 00 00 62  00 00 00 00
```

toe's `thp` test (`tests/thp_test.cpp`) round-trips every message and
checks that skipping and defaulting behave as §3 requires.
