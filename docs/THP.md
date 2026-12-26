# The Tab Hosting Protocol (THP)

Draft 3 · protocol version 2 · a proposal, open for review. MIT.

- Reference code, C++23 with no dependencies: `toe/thp/thp.hpp` (the
  messages and their codec) and `toe/thp/inband.hpp` (the tty carrier).
- Test vectors for a codec in any language: `docs/thp-vectors.json`
  (Appendix B).
- A checker for a host, and a host small enough to read in one sitting:
  `thp-check` and `thp-host` (§12.3).
- A checker for a terminal, and a terminal small enough to read in one
  sitting: `thp-check --terminal` and `tools/thp_term.py` (§12.3).
- What ships today and what is only written down: §15. What changed since
  draft 2: Appendix E.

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
   a daemon on your machine or on one you     any terminal emulator
   ssh into, a multiplexer's server
              └──────────── THP ─────────────┘
```

A host needs **no VT emulator** to be conforming, so a minimal host is a few
hundred lines. A terminal already has one.

**If you make a terminal.** A THP tab is a tab of yours whose pty is
somewhere else. Your emulator, renderer, scrollback, selection, search,
images and key encoding do not change, and nothing sits between them and
the program: no second emulator, no passthrough, no `TERM=screen`. Every
feature you ship works in a session that outlives your window, on this
machine or another, the day you ship it.

| what a tab does with a pty | what it does with THP |
|---|---|
| read output | `out`, after one `snapshot` when it attaches |
| write keys, pastes, mouse reports | `in` |
| set the window size | `size` |
| see the program exit | `ended` |
| start a program | `open` |
| *(nothing: a pty dies with its terminal)* | `attach` by offset: the program was never yours to lose |

That is levels 1 and 2 of §12: a dozen message types behind a 13-byte
frame header, and no change to how a tab is drawn. Appendix D walks
through it, `tools/thp_term.py` is all of it in 250 lines of Python, and
`thp-check --terminal` tells you when yours is right (§12.3). Everything
past that (surviving reboots, forwards, relays) is
optional and asked for by name.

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
| two terminals want one tab | one shows it; the other is told and can take it back | one terminal per tab, `error` 5 (§8) |
| a tab moves to a window of another size | its screen arrives made for that size, never bytes drawn for another | output is drawn for a size (§8) |
| a password prompt in a remote tab | the terminal knows input is secret | `mode` (§5.3) |
| port forwards, the ssh agent | they keep working through drops | channels on the link, not on ssh (§13) |

## 1. Words

MUST, MUST NOT, SHOULD, SHOULD NOT and MAY are meant as in RFC 2119.
Section numbers are stable from draft to draft: code cites them.

- **Host**: holds programs on ptys and outlives any terminal.
- **Terminal**: shows tabs and sends input.
- **Link**: one THP stream between a terminal and a host. A terminal may
  hold several links to one host (one per window, say); a host treats each
  as a terminal of its own.
- **Tab**: one program on one pty. A host names its tabs with `u64` ids. A
  terminal may arrange several tabs as splits of one visual tab; that is
  presentation, not protocol (§9).
- **Shown**: a tab is shown on the one link that attached it last (§8).
- **Offset**: the number of output bytes a tab has produced since it
  started. Every output byte has exactly one offset, and offsets never go
  back.
- **Snapshot**: bytes that rebuild a tab's screen as it was at an offset
  (§6), for a screen of one size (§8).
- **Place**: a machine, as the host that reaches it names it (§11).

## 2. Transports

THP is one framed message stream. It runs over either of two transports.

### 2.1 Direct

Any reliable, ordered, private byte stream: a unix socket, a named pipe, the
stdio of `ssh dev some-host-command`. Frames are sent as binary (§3).

A host SHOULD offer a stdio entry point, for example `thp-host --stdio`,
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

**A tty is shared ground**, so an in-band link has three rules a socket
does not need:

- **The host owns its tty while the link is up.** Before it asks (§4.2) it
  turns off the tty's echo and line editing (raw mode), or the terminal's
  answer is echoed onto the screen and handed to a shell. It puts the tty
  back when the link ends.
- **The terminal's right to send lapses.** If the host dies, its tty goes
  back to a shell, and a frame sent then is typed at a prompt. So a host
  on an in-band link sends something at least every **2 s** (a `ping`
  when it has nothing else), and a terminal MUST NOT send any frame on an
  in-band link that has brought it nothing for **5 s**: the link is over,
  its key is void, and the tab is an ordinary tab again. A host that ends
  the link on purpose sends `bye` first, and then reads and drops input
  for a moment before it gives the tty back.
- **Something may sit in between.** A multiplexer between the host and the
  terminal swallows APC strings unless told to pass them on, and answers
  DA1 itself: the host sees DA1's answer first and stays an ordinary
  program. That is the right outcome. Nothing here asks a multiplexer to
  change.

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
| `str` | `n:u32` then `n` bytes of UTF-8. A receiver shows what is not UTF-8 as U+FFFD, and never as control characters |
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
   used only after both sides list that extension's name in `caps`:
   `0x80–0xbf` are registered here, one meaning each, so two extensions
   never read each other's frames (Appendix C lists them and says how to
   add one); `0xc0–0xff` are anyone's, for experiments between consenting
   builds.

Rules 2 and 3 hold for a record too, inside its own `n` bytes: a record
may gain fields like a body may, even as an element of a list.

A peer never refuses another peer for being newer (§4.4).

## 4. Starting a link

### 4.1 Direct

Each side's first frame is `hello`. Nothing else may come first. **The
terminal speaks first**, as soon as the transport is up; a host MAY wait
for the terminal's `hello` before it sends its own, so it never writes to
something that is not a terminal. A side that has heard no `hello` after
a few seconds (5 s is usual) closes the link: whatever is there does not
speak THP.

After its `hello` a host sends `tabs`, and sends it again, whole, whenever
the list or anything in it changes. A terminal never asks for the list.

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
   question and valid only on that tab. The `1` in the question and in
   the answer is the carrier's own revision (this section and §2.2), not
   the protocol's version: that is said in `hello`.

   If the host sees the DA1 reply first, the terminal does not support THP.
   The host then stays an ordinary program, or a classic multiplexer. A
   host waits for one of the two for as long as it would wait for DA1
   alone (1 s is usual), and takes silence as *no*.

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
`direct=thp-host --stdio`. A terminal that knows how it reached the host
(it ran `ssh dev` itself) MAY open `ssh dev <command>`, attach the same
tabs there with `have` set (§6), and send `bye` on the in-band link. Users
see nothing happen.

### 4.4 Versions

`hello.version` says which revision of this document a side follows.

| version | document | what a peer may rely on |
|---|---|---|
| 1 | draft 2 | the frames of §5 |
| 2 | draft 3, this one | also: one link shows a tab at a time (§8); a host never sends a terminal output drawn for another size than the one it said (§8); `error` codes mean what §5.4 says |

Everything else is asked for by name, in `caps`. A side MUST NOT refuse a
peer for saying a higher version, and SHOULD work with a lower one: what
version 1 does not promise, a version 2 terminal does for itself (§8). A
side that cannot do what was asked for a peer that old says so with
`error` 7.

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
| 0x06 | `snapshot` | H→T | ✓ | `at:u64` `format:str` `cols:u16` `rows:u16` `data:bytes`: the screen at `at`, for a screen of that size (§6, §8) |
| 0x07 | `out` | H→T | ✓ | `data:bytes` |
| 0x08 | `in` | T→H | ✓ | `data:bytes` |
| 0x09 | `size` | T→H | ✓ | `cols:u16` `rows:u16` `px_w:u16` `px_h:u16` |
| 0x0a | `sized` | H→T | ✓ | `cols:u16` `rows:u16`: a size mark in the tab's stream (§8.1), only to a terminal that lists `sized` |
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
| 0x7e | `error` | ↔ | ✓ or — | `code:u32` `text:str` (§5.4) |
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
- `open` starts a tab and shows it to nobody: the terminal `attach`es the
  id that `opened` brings, like any listed tab. `req` is the terminal's
  own number for the request, echoed in `opened`.
- `attach.have` is the offset the terminal already holds the tab's output
  up to. All ones (`0xffffffffffffffff`) means *nothing*.
- `attach.cols`/`rows` are the size the terminal shows the tab at. Not
  zero, they set the tab's size as `size` does (§8).
- `tabs` is always the whole list, never a change to one.
- `ended.code` is the program's exit status; a program killed by signal
  *n* reads as 128 + *n*, and −1 means the host does not know.
- `meta` is what the host knows of a tab that the terminal may not: a
  title it was given, the program's folder and name as the OS reports
  them. The same three fields are in `TabInfo`.
- `claim` makes a tab opened with `open.flags` bit 0 an ordinary one: it
  no longer ends with the link that opened it.
- `open.place` empty means the host itself. A relay (caps `relay`) opens
  the tab at that place instead, and answers with its own id for it. A
  terminal sets it only when the host lists `relay`.
- `env` is added on top of the host's own environment.
- `who` names the software, for example `myterm 1.0`.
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
  - `sized` (a terminal's): it keeps to size marks (§8.1).
  - `handoff=<kind>`: the host can hand over a pty (§2.3).
  - `x-<vendor>-<name>`: extensions.

### 5.1 A tab's life, as types

Each tab, per link, is in exactly one state. Only the listed frames are
legal in each state. A frame that is not legal is dropped, and an `error`
2 MAY be sent.

```
  Restored ── attach ──┐      (the host starts the program again, §6.1)
            open/opened ─┤            ┌─ ended ──► Gone(code)
                         ▼            │
  Listed ── attach ──► Shown(at) ─────┤
     ▲                  │  out  in  size  sized  ack  checkpoint  meta  took  mode  snapshot
     ├──── detach ──────┤
     └─── error 5 ──────┘      (another link attached it, §8)
                        └─ end ──► (host hangs up) ──► ended ──► Gone
```

- `Restored`: listed with state 3. Its program is gone, its screen is not.
  `end` discards it.
- `Listed`: the tab is in `tabs`, and no `out` flows for it on this link.
  `end` is legal here too: a terminal may end a tab it does not show.
- `Shown(at)`: the host sends `snapshot(at)` (if needed), then `out` frames
  whose bytes continue from offset `at`, with no gap or overlap. This holds
  until `detach`, `ended`, `error` 5, or the link closes. A `snapshot` in
  the middle of it starts the count again from its own `at` (§6).
- `Gone`: terminal. The id is never reused by that host.

An `attach` that fails leaves the tab as it was, and says why: `error` 1
(no such tab), 3 (another terminal keeps it) or 6 (§6.1).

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

### 5.4 Errors

`error.code` is for the program, `error.text` for the person: a terminal
shows the text and acts on the code. `tab` 0 means the error is about the
link. A code a receiver does not know is code 0 to it.

| code | name | about | means | the receiver |
|---|---|---|---|---|
| 0 | — | either | only the text says | shows it |
| 1 | `no-tab` | a tab | no such tab: it ended, or never was | forgets the tab |
| 2 | `refused` | either | a frame this side does not take, or not in this state (§5.1) | has a bug, or a newer peer |
| 3 | `busy` | a tab | another terminal has the tab and keeps it (§8) | lists it as shown elsewhere; MAY ask again on the user's word |
| 4 | `place` | a place | a place could not be reached, or could not do what was asked (§11) | shows the text |
| 5 | `taken` | a tab | another terminal attached the tab this link showed (§8) | stops sending for it; offers to take it back |
| 6 | `no-revive` | a tab | a restored tab's program could not be started (§6.1) | leaves it restored |
| 7 | `too-old` | the link | the sender needs a newer peer for what was asked (§4.4) | carries on without it |
| 8 | `inexact` | a tab | the snapshot that follows may not be the screen as it was: the host dropped output (§6), or could not read some at the size it was drawn for (§8) | MAY say so; the program's next redraw makes it exact |

No error closes a link. A side that must close one sends `bye`.

## 6. Offsets, resume, snapshots

On `attach(have)`:

- **Resume:** if the host still holds the output from `have` onward, and
  all of it was produced at the size the tab has now (§8), it MUST send
  `out` starting at `have` and no snapshot. This is a reconnect: exact,
  and with no redraw.
- **Otherwise** it sends `snapshot(at)` and then `out` from `at`. A host
  that still holds a tab's output from offset 0, all of it produced at the
  tab's size, MAY leave the snapshot out and send `out` from 0: the bytes
  are the tab. A terminal that asked with `have` = *nothing* and is sent
  no snapshot counts from 0.

A snapshot MAY also arrive in the middle of a shown tab's stream: the host
skipped ahead (§7). The terminal replaces the tab's screen and history
with it and goes on from its `at`.

A snapshot is identified by `format`:

- `vt` (REQUIRED): bytes that, fed to a terminal in its initial state of
  `cols × rows`, recreate the scrollback the host kept, the screen, the
  cursor, the modes, the title and the alternate screen. Any terminal can
  consume it, because it is just VT. It means what it says only on a
  screen of exactly that size (§8).
- Other formats are used only when both sides list them (Appendix C has
  one). The terminal lists what it reads in `attach.formats`, and the
  host picks the first one it can write.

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
  nothing was dropped; if something was, it sends `error` 8 before the
  snapshot.

**Recommended:** a terminal checkpoints when the output since its last
checkpoint passes 1 MiB, when output has been idle for a second or two,
right after a `size` it sent has taken effect (so the host's newest screen
is one of the tab's size), and before `detach` or `bye`.

### 6.1 Surviving the host's restart

Programs die with their machine. Their screens need not. A host that lists
`restore` keeps, on disk, what it needs to bring each live tab back: its
newest snapshot and the output after it, its size, title and **current**
folder (where the program is now, not where it started).

- It writes that often enough to lose little to a power cut (every 30 s
  while a tab prints and 2 s after a tab opens, ends or moves is a good
  rhythm), and in full when asked to stop (`SIGTERM`, a session ending, a
  shutdown).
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
- A terminal acks after it has *processed* output, not merely received it,
  and often enough that a host never stops for a terminal that keeps up:
  it MUST NOT leave more than half its window processed and unacked. How
  often beyond that is its own choice (every frame, every 64 KiB, a
  quarter of a window). An ack is a count, and a host takes the highest it
  was given.
- What a host does with output beyond the window is its own choice:
  - stop reading the pty, which throttles the program as a terminal would;
  - buffer it;
  - or **skip ahead** with a fresh snapshot, for slow links. A host SHOULD
    skip ahead rather than block a program because a network is slow.
- A snapshot that skips ahead starts the count again at its `at`. A host
  MUST NOT skip ahead before the terminal has acked at or past the point
  its stream last started from (the offset it resumed at, or the last
  snapshot's `at`): a terminal that stops reading is owed one snapshot and
  one window, not one after another for as long as the program prints.
- A snapshot counts as output read up to its `at`: the terminal's count,
  and so its acks, go on from there. A terminal acks a snapshot's `at`
  once it has processed the snapshot, as it would output: a program may
  have run past that screen before a byte could follow it (the host no
  longer holds what comes next), and then that ack is the only one there
  can be. A host that hears nothing of the kind from a terminal that
  still reads and speaks (an older one) SHOULD NOT leave its tab standing
  for good: it MAY skip it ahead again once the terminal has taken all it
  was sent and has been heard from since.
- A host need not send a screen with all its history every time it skips
  ahead. Where both sides have agreed to it (an extension: Appendix C), a
  skip ahead MAY carry the screen alone, and the whole follows once the
  terminal has caught up or the program has stopped.
- The window bounds what a terminal has not *processed*. It says nothing
  of what a network holds: a TCP send buffer and an ssh channel take
  megabytes ahead of what the link has carried, every tab of a link shares
  that one stream, and a key's echo in one tab waits behind all of another
  tab's flood that is in it. A window that is 11 ms of a LAN is two
  seconds of a phone. A host SHOULD therefore also bound what it has *on
  its way*, by what the link carries:
  - a `ping` (§7.1) in the host's stream is a mark: its `pong` says every
    byte before it has arrived;
  - what arrives between marks, over a span no shorter than a round trip
    (links pass bursts), is what the link carries; a mark sent with
    nothing before it times the round trip;
  - that holds for a span the link was full in: one the host had no more
    to send in says the least the link carries, and a few KB sent at once
    on an empty link are no full link (what is on its way is queued when
    it has been for longer than the round trip, not when it is much). A
    mark never answered says nothing of the link at all;
  - a span goes on across a moment the link is empty. A host that holds
    a flood to little on its way sees a near link run empty between one
    mark and the next: started anew each time, no span is ever a span
    long, nothing says what the link carries, and whatever put it at
    little keeps it there (hand 0.6.4: one `pong` 50 ms late on an idle
    link, then 8 KB on its way at most and a flood at 7 MB/s for that
    link's life, on a LAN that carries 11.5). A span starts anew once
    the link has stood empty for as long as a span is at least;
  - no more of a flood or a screen goes than the link carries in a round
    trip and a moment (hand: 12 ms). Less than the round trip's worth
    and a far link stands empty; a little is sent whatever is on its way
    (an echo, a prompt).
  Nothing is asked of the terminal but what `ping` asks already: an
  answer at once. A host MUST NOT wait for a `pong` for good.

### 7.1 Liveness

A reliable stream can stall without breaking: a suspended laptop, a NAT
that forgot the flow, a hung process at the far end of a relay. TCP
notices after minutes, ssh's keepalives notice only for their own hop.
`ping` notices end to end, in seconds:

- A side that lists `ping` answers each `ping` with `pong(id)` at once,
  ahead of queued output if it can.
- A side MAY ping a peer that lists `ping` when the link has been quiet
  for a while (5 s is usual). A link that brings nothing at all for 3
  pings' worth (15 s) is dead: close it and reconnect. An in-band link
  is stricter, and not optional (§2.2).
- The time from `ping` to `pong` is the link's round trip; a terminal can
  show it (*dev · 84 ms*) and use it to decide when to predict echo (§5.3).

## 8. Size

A tab has **one size** and **one terminal**: the link that attached it
last.

- **`attach` takes the tab.** If another link showed it, the host sends
  that link `error` 5 for the tab, and from then on the tab is merely
  listed there: no `out` comes, and its `in` and `size` are dropped.
- **The user decides who has a tab, by using it.** A terminal that was
  sent `error` 5 SHOULD say where the tab went and offer it back, and
  attach again only on the user's word (a key typed into it, a click).
  Never by itself: two terminals that each take a tab back on their own
  trade it for ever.
- **A host that cannot take a tab from the link that has it** refuses the
  attach with `error` 3 and changes nothing. That is the case while the
  tab's pty is handed to that link (§2.3): nobody else can read it.
- An `attach` with `cols` and `rows` not zero sets the tab's size before
  anything is sent for it. `size` sets it afterwards. `px_w` and `px_h`
  are the grid in pixels, 0 if unknown; programs that draw pictures read
  them, so a change of those alone is a change too.
- A `size` for a tab the link does not show is dropped.
- A host clamps what it is told to what a screen can be (§12.1).

**Output is drawn for a size.** A program draws for the size its tty had
when it wrote: a full-screen program addresses rows and columns, a shell
counts the rows of its prompt. Read by a screen of another size, those
bytes are not a slightly different picture. They are a wrong one: boxes
redrawn across each other, a status line in the middle of the text. No
later byte repairs what scrolled away. So THP never hands a terminal
output drawn for another size than the one it was told:

1. **A host resumes only within one size.** `attach(have)` is answered
   with `out` from `have` only if the tab's size has not changed since
   offset `have`, counting the change this attach itself makes. Otherwise
   the answer is a snapshot (§6). A host needs one number per tab for
   this: the offset at which its size last changed.
2. **A snapshot is made for the size it says.** `snapshot.cols` and
   `rows` are the tab's size when it is sent, which is the size the attach
   asked for. A host that keeps a screen (an emulator, or a terminal's
   checkpoint) reads every byte into it at the size the byte was produced
   at: it folds what it holds before it applies a change of size, and
   resizes the kept screen after. A host with no emulator cannot resize a
   checkpoint: it serves it as it was given, saying the size the tab had
   when it was given (rule 3 does the rest), and output it holds from
   before a later change of size it either marks (§8.1) or sends after
   `error` 8.
3. **A terminal reads a snapshot at the snapshot's size.** If that is not
   the size it shows the tab at (it resized while the attach was on its
   way, or the host is of version 1), it feeds the snapshot to a screen of
   `snapshot.cols × rows`, resizes that screen to its own as it would on a
   window resize, and sends `size` again.
4. **Towards a version 1 host**, which resumes whenever it holds the
   bytes, a terminal attaches with `have` = *nothing* whenever another
   link has shown the tab since it last did (it was sent `error` 5, or
   `tabs` listed the tab as shown while it did not show it).

Draft 2 let several terminals show one tab, at one terminal's size,
cropped or padded in the others. Nobody built it, and a tab drawn for
someone else's window is the thing users leave multiplexers over. Looking
at a tab another terminal has, without taking it, is a different need
with a different answer: a picture of its screen (Appendix C,
`x-hand-peek`).

### 8.1 Size marks: `sized` (optional)

One race is left, and every remote terminal has it: a terminal resizes,
and the bytes still on their way were drawn for the old size. Over a slow
link that is a torn screen on every resize.

A terminal that lists `sized` in caps asks to be told **where in the
stream each size begins**. To such a terminal the host sends
`sized(cols, rows)` for a shown tab:

- right after the `snapshot` (or `took`) that answers its `attach`, saying
  the size the stream starts at;
- where a change of size takes effect, between two `out` frames: the host
  reads what the pty holds, applies the size, and sends the mark before
  any `out` it reads after.

The terminal keeps its screen for that tab at the last marked size, and
changes it when it reads a mark, not when its window changes. Between its
own `size` and the mark that answers it, it shows the old grid in the new
window, padded or cropped, for as long as one round trip takes.

With marks a host MAY resume across a change of size (rule 1), sending a
mark at each change it kept: the terminal reads every byte at the size it
was drawn for, and ends at its own. A host that kept none of that sends a
snapshot, as it would without marks. A host never sends `sized` to a
terminal that does not list it.

## 9. Layout

A host that lists `layout` stores one opaque blob for each `who`, and
returns it after `hello`. Terminals put their own arrangement in it: windows,
which tabs are split together, focus. Hosts never interpret it.

## 10. Security

What each side can be made to do, and by whom:

| who | can | cannot | because |
|---|---|---|---|
| a program in a tab, a `cat`'d file | write `ESC _ thp ? 1 ESC \`, and so make the terminal *offer* its tabs | show anything, or read a key, until the user says yes | consent (§4.2) |
| the same | write frames once it holds a link | do more than a program in that tty already can: show output, read what is typed into its own tabs | "what a host may cause", below |
| pasted text, a file dragged in | reach the host's tty as bytes | be taken for the terminal's frames | the key was never on screen (§2.2); a terminal strips APC from pastes |
| another user on the machine | — | reach a local link | owner-only sockets, checked peer |
| the network | drop, delay or reorder nothing THP sees | read or alter a link | THP runs inside ssh, or a local socket; it has no listener |
| a hostile or broken host | waste the terminal's time | make it allocate without bound, run a program, open a file, touch another tab | §3 limits, "what a host may cause" |
| a hostile or broken terminal | run programs on the host as its user (that is what a terminal is for) | hurt another link's tabs, or the host | §12.1 |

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

A terminal may itself be a host: a host on your own machine that holds a
link to the host on dev shows dev's tabs to your window as its own. That
is a relay, and it is how a remote tab survives your terminal, your
network and your reboot at once.

- Ids are per link. A relay maps them.
- A relay lists each relayed tab with `TabInfo.place` set to where it runs
  (`dev`). A host's own tabs have place `""`.
- **One hop.** A relay relays a host's own tabs, never tabs that host
  relays in turn: a relay ignores a `TabInfo` that reaches it with `place`
  set, and a host lists only its own tabs to a terminal it knows to be a
  relay. Two machines that reach each other would otherwise each list the
  other's copies as new tabs, without end, and ending a copy would end the
  one program behind all of them. To reach pi, link pi.
- A relay that finds its own `instance` in the `hello` of a host it reached
  has reached itself, and closes the link.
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
- **More than one link.** A link over a network is one stream, and a
  packet lost in it holds back every tab's bytes behind it until it is sent
  again: a quiet tab stands still behind another tab's flood, whatever the
  host keeps on its way (§7). A relay MAY hold a second link to the same
  host (the same command, run again: a connection of its own) and show the
  tabs that print most on it. The host needs to know nothing of it: `attach`
  takes a tab, and the link that had it is sent `error` 5 (§8). So, to move
  a tab from link A to link B, the relay
  - sends `attach` on B with `have` set to the offset A has brought it to,
    and goes on reading the tab on A;
  - keeps what B says of the tab, unread, until A says `error` 5 for it.
    The host sent A everything up to some offset before that, and sends B
    everything from `have`: of B's stream the relay skips what A brought
    past `have`. A `snapshot` on B starts the stream over, and nothing of
    what follows it is skipped;
  - acks on B from `have`: the host counts B's window from where B was
    asked, so what A brought past `have` is acked on B as B brings it again
    (acked only for bytes that are new, B is owed an ack that never comes
    whenever more than the ack interval was still to come by A);
  - holds the keys typed from the `attach` until B's `took`, and sends them
    on B after it. On A they could arrive after the host has given the tab
    to B, and a host drops the keys of a link that does not show the tab.
    Keys A lost are counted by B's `took`, as on any reattach.

  An `ended` on A before its `error` 5 ends the tab: all of its output came
  by A. A's link dropping before it is the same as its `error` 5. B's
  `hello` names the host's `instance`: a second link answered by another
  host is closed. A host's listing (`tabs`) comes on every link; a tab
  missing from it is gone when the link that shows the tab says so.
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
| **1. Show** | `hello` `tabs` `open` `attach` `out` `in` `size` `ack` `detach` `end` `ended` `error`, `vt` snapshots, one terminal per tab (§8) | `hello`, show `Listed` tabs, `attach`, read a `vt` snapshot at its size (§8), `in`, `size`, `ack`, `end`, act on `error` 1, 3 and 5 |
| **2. Resume** | keep output and honour `have`, within one size (§8) | remember offsets and reattach with `have` |
| **3. Keep** | `checkpoint` in caps | send `checkpoint` |
| **4. Arrange** | `layout` | send and restore `layout` |
| **5. Survive** | `ping`, `took`, `restore` (§6.1) | `ping` and reconnect; check `took` after reattach (§5.2) |
| **In-band** | §4.2 discovery, §2.2's three rules | §4.2, plus consent, plus key, plus the 5 s rule |

A minimal level 1+2+3 host has no emulator: it is ptys, a ring buffer per
tab, and this framing. `mode` (§5.3), size marks (§8.1), handoff (§2.3),
relays (§11) and channels (§13) are optional at every level: each is asked
for by name, and a peer that does not know the name loses nothing else.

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
an encoder's unsent queue is plain bytes. On POSIX a host can write that
state, keep every descriptor across `exec`, and become the new binary in
the same process. Terminals see no gap and no new `hello`. A host that does
this SHOULD first have the new binary read the state in a separate process,
and stay as it is if that fails. It MAY say so in `hello` with vendor caps
(Appendix C).

### 12.3 Proving it

A claim to speak THP is checked, not read:

- **A codec**: `docs/thp-vectors.json` holds every message as the values
  it carries and the bytes it is, the rules of §3 as bytes a decoder must
  take and what it must read them as, and the tty carrier as the exact
  strings (Appendix B). `tools/thp_vectors.py` is a whole codec in Python,
  written from §3 and §5 alone, that passes them: about what a codec
  costs in any language.
- **A host**: `thp-check -- <command>` runs a host's stdio entry point
  (§2.1) as a terminal with no window. It opens tabs running small shell
  programs whose output it can predict and holds the host to what a
  terminal may rely on: byte for byte where the spec is byte for byte
  (offsets, resume, the window), and by reading the host's snapshots with
  an emulator where it is about screens. Each line names its section.

  ```
  $ thp-check -- ssh dev thp-host --stdio
    ok    §6     `attach(have)` resumes: no snapshot, and `out` goes on at that very byte
    ok    §8     a second link's `attach` takes the tab: the first is sent `error` 5 for it
    ok    §7     no more than `window` bytes of `out` are sent ahead of the terminal's `ack`
    …
  PASS: 31 held, 0 failed, 2 notes
  ```
- **A terminal** is written against a host that is known to be right.
  `thp-host` is a whole host in one file, with no emulator: ptys, the
  output it kept, where in it each tab's size changed, and the framing.
  It passes `thp-check`, it is the other end to develop a terminal
  against (`thp-host --stdio` over ssh, or its unix socket), and it is
  the measure of the claim on this page that a host is a few hundred
  lines.

  Then it is checked the same way a host is. `thp-check --terminal` is a
  host on its stdin and stdout: point the terminal at it as at any host
  (`ssh dev thp-check --terminal`, or the command alone). It lists one
  tab, and that tab's screen is the report, written as each thing is
  found out; the same lines go to a file, since a terminal that fails
  early shows nothing. It asks two things of the person: type a word,
  and take the tab back when the terminal offers it. Half way it drops
  the link on purpose, and what the terminal attaches with when it comes
  back is the heart of the protocol.

  ```
    ok    §4.1  the terminal speaks first, and `hello` is its first frame
    ok    §6    `have` is nothing for a tab it never showed
    ok    §8    a snapshot made for another size (80x23) is answered with `size`
    ok    §7    a whole window of output (1024 KiB) is read and acked: half of it or less is left unacked
    ok    §6    after the link dropped it attaches with `have`: the byte it had read up to
    ok    §8    sent `error` 5, it does not take the tab back by itself
    …
  PASS: 13 held, 0 failed, 0 notes
  ```

  `--trace` writes every frame the terminal sent beside the report.
- **A terminal to read**: `tools/thp_term.py` is levels 1 and 2 in one
  Python file, written from this document and the codec above. It has no
  screen of its own (the terminal it runs in draws), so what is left is
  exactly what a terminal adds to show a THP tab. `thp_term.py -- ssh
  dev thp-host --stdio` is a session that outlives the window. It passes
  `thp-check --terminal`, it shows `hand keep`'s tabs unchanged, and two
  copies of it with one rule broken each are failed by the checker on
  that rule's line alone (`tests/thp_term_test.py`).

So each half is checked by code that shares nothing with it: the C++ host
by a terminal written from the document, and that terminal by the
checker. What the terminal checker cannot see is the screen. That a
snapshot is drawn right is still the terminal maker's to look at.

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

## 15. Status

A proposal earns trust by saying what runs. As of this draft:

| part | specified | reference code | shipped in |
|---|---|---|---|
| frames, codec, evolution rules (§3) | yes | toe `thp.hpp`; an independent Python codec passes the vectors | hand, `thp-host` |
| direct transport, levels 1–5 (§5–§8, §12) | yes | checked by `thp-check` | `hand keep` (host), hand's relay (terminal) |
| a host with no emulator, levels 1–4 | yes | `thp-host`, checked by `thp-check` | reference only |
| a terminal, levels 1–2 | yes | `tools/thp_term.py`, checked by `thp-check --terminal` | reference only |
| handoff (§2.3) | yes | — | hand: every local tab, POSIX and ConPTY |
| restored tabs (§6.1), in-place upgrade (§12.2) | yes | — | `hand keep` |
| relays (§11) | yes | — | `hand keep`, in daily use over ssh |
| channels (§13) | yes | codec | nothing yet |
| size marks (§8.1) | yes | host side in `thp-host` | no terminal yet |
| in-band transport (§2.2, §4.2) | yes | toe `inband.hpp` (carrier, scanner, tests) | nothing yet: no host asks, no terminal answers |
| a second terminal emulator that ships it | — | — | wanted |

Two things follow. The in-band carrier and channels are the parts most
open to change: their bytes are fixed by tests, but nobody has lived with
them. And every
shipped implementation so far comes from one codebase; the vectors, the
Python codec and terminal, `thp-check` both ways round and `thp-host`
exist so that the next one need not.

Comments, corrections and implementations: the repository this file is in.

## Appendix A. Example: `ssh dev`, then dev's tabs open locally

```
you type     ssh dev                       (in a tab of your terminal)
dev's shell  runs its THP host's hook:     ESC _ thp ? 1 ESC \  ESC [ c
terminal     replies (input):              ESC _ thp ! 1 ; k3J9…Qa ESC \   ESC [ ? 62 ; … c
host         ESC _ thp ; <hello{2, "thp-host 0.1", "dev", [checkpoint, ping, snap=vt, direct=thp-host --stdio]}> ESC \
host         ESC _ thp ; <tabs[{7,"vim",…},{9,"cargo watch",…}]> ESC \
terminal     ESC _ thp ; k3J9…Qa ; <hello{2, "myterm 1.0", "", [window=1048576]}> ESC \
terminal     chip on the tab:              dev has 2 tabs · Open
you click    Open
terminal     ESC _ thp ; k3J9…Qa ; <attach tab=7 {120,40, have=nothing, [vt]}> ESC \  (and tab 9)
host         took(7, 0)  snapshot(7, at=48213, vt, 120x40)  out(7, …)  ...
             the two tabs appear next to yours, marked "dev"
later        the terminal opens `ssh dev thp-host --stdio` and moves both tabs there with have=<offsets>
```

## Appendix B. Test vectors

`hello{version=1, who="a", place="b", caps=[]}` with tab 0 encodes as:

```
19 00 00 00  01  00 00 00 00 00 00 00 00  01 00  01 00 00 00 61  01 00 00 00 62  00 00 00 00
```

`docs/thp-vectors.json` has the rest, for a codec in any language:

- `frames`: every message of §5, as `fields` (its values in wire order)
  and `hex` (its bytes). Encode the one, compare with the other; decode
  the other, compare with the one.
- `decoding`: the rules of §3 as bytes a decoder must take and what it
  must read them as: a message, nothing (a frame it skips, or half of
  one), or damage (close the link).
- `inband`: the tty carrier (§2.2, §4.2) as the exact strings, with the
  frame each carries.

The file is generated from the reference codec, and a test fails when the
two part ways (`tests/thp_vectors_test.cpp`). `tools/thp_vectors.py` reads
it with a codec of its own.

## Appendix C. Registered extensions

Types `0x80–0xbf` have one meaning each, listed here, and are sent only
to a peer that lists the extension's name in `caps` (§3 rule 4). To add
one: pick a name `x-<vendor>-<name>` and free numbers, and send a change
to this table with the bodies. A number is never reused. An extension
that two independent implementations ship is a candidate for a core type
and a name without `x-`.

| type | name | dir | cap | body |
|---|---|---|---|---|
| 0x80 | `reach` | T→H | `x-hand-place` | `name:str` `argv:list<str>`: reach place `name` by running `argv`, whose stdio speaks THP |
| 0x81 | `leave` | T→H | `x-hand-place` | `name:str`: drop the link to that place (its tabs live on there) |
| 0x82 | `places` | H→T | `x-hand-place` | `list<PlaceInfo>`: every place and how its link is, after `hello` and on change |
| 0x83 | `ask` | T→H | `x-hand-place` | `id:u32` `place:str` `text:str` `kind:u8`: a question ssh has for the user (askpass) |
| 0x84 | `prompt` | H→T | `x-hand-prompt` | `id:u32` `place:str` `text:str` `kind:u8` `done:u8`: that question, to every terminal that can show it |
| 0x85 | `answer` | ↔ | `x-hand-prompt` | `id:u32` `cancel:u8` `text:str` |
| 0x86 | `take` | T→H | `x-hand-yield` | `tab:u64`: the `attach` of that tab that follows is the user's word; a terminal that holds it is asked to let go instead of the attach being refused |
| 0x87 | `yield` | H→T | `x-hand-yield` | `tab:u64` `by:str`: another terminal asks for this tab; the one that has it detaches, or keeps it and the asker is sent `error` 3 after 3 s |
| 0x88 | `lent` | H→T | `x-hand-yield` or `x-hand-lent` | `list<OpenTab>`: this host's tabs that only a link from another machine shows, and whose |
| 0x89 | `named` | T→H | `x-hand-title` | `tab:u64` `title:str`: the tab's title, from the terminal that reads its output (a handed-off tab is read by nobody else) |
| 0x8a | `peek` | T→H | `x-hand-peek` | `req:u32` `tab:u64` `have:u64` `wait:u8`: the tab's screen as it is now, unless it is still as at `have`; with `wait`, held until it changes |
| 0x8b | `peeked` | H→T | `x-hand-peek` | `req:u32` `tab:u64` `state:u8` (0 screen, 1 same, 2 none) `at:u64` `cols:u16` `rows:u16` `why:str` `data:bytes` |
| 0x8c | `part` | H→T | `x-hand-parts` (the terminal lists it) | `tab:u64` `first:u8` `thin:u8` `data:bytes`: what the data of the tab's next `snapshot` begins with (`first` 1 starts over); `thin` 1: that snapshot is the screen without its history, and the whole follows |

These carry their tab in the body; the frame's `tab` is 0. The records
(`PlaceInfo`, `OpenTab`) and every field's meaning are in hand's
`include/hand/core/keep_wire.hpp`, in the same form as toe's `thp.hpp`.

What they are for, since any host and terminal may want the same:

- **`take`/`yield`** move a tab between terminals by asking, where a bare
  `attach` takes. They are how a tab whose pty is handed off (§2.3) can
  move at all.
- **`peek`** shows a tab another terminal has, without taking it, resizing
  it or asking anyone: a tab overview, a preview, a second screen that
  follows along. Nothing is attached; the answer is the screen alone, at
  the size its terminal gave it.
- **`named`** lets the terminal that reads a tab's output tell the host
  the title its program set, so every other terminal lists it by name.
- **`part`** is for a link that carries many tabs (a relay's, §11). A
  snapshot is one frame, and a screen with ten thousand lines above it is
  megabytes: on a shared link that frame is in front of every other tab's
  next byte for as long as the link takes to carry it. In parts of an
  `out` frame's size the other tabs' output goes between them. And a
  flood that outruns the link is one skip ahead after another (§7), each
  one's history thrown away by the next: a `thin` snapshot is the screen
  alone, and the host sends the whole once the terminal has caught up or
  the program has stopped. A terminal that loses the link while its last
  snapshot was thin attaches again with no `have`.

Caps that carry no frames: `x-hand-sized` (what version 2 now says for
every host: no resume across a change of size, §8), `x-hand-held` (this
link lets go of a tab when asked), `x-hand-upgrade`, `x-hand-pid`,
`x-hand-gen` (+1 per upgrade in place, §12.2), `x-hand-since`,
`x-hand-refused`. Snapshot format: `x-toe-pack-1`, toe's own screen and
history, cell for cell (`toe/term/pack.hpp`); a pack says its size, and a
reader resizes it to its own.

## Appendix D. A terminal in a day

Levels 1 and 2, for a terminal that already draws tabs. Per THP tab you
keep three things: its id, the offset you have read up to (`at`), and the
screen you already have a type for.

```
the link comes up     send hello{2, "myterm 1.0", "", ["window=1048576"]}
hello                 remember the host's version and caps
tabs(list)            offer the ones you do not show; drop what left the list
the user opens one    send attach{tab, cols, rows, have = nothing, ["vt"]};  at = 0
snapshot(tab)         a fresh screen of snapshot.cols x snapshot.rows; feed it data;
                      at = snapshot.at;  if that is not your size: resize it, send size
out(tab, bytes)       feed them;  at += len(bytes);  now and then: send ack{tab, at}
a key, a paste        send in{tab, bytes}          (exactly what you would write to a pty)
the window resizes    send size{tab, cols, rows, px_w, px_h}
ended(tab, code)      the program exited: say so, the tab is over
error(tab, 5)         another terminal took it: stop typing into it, offer it back
                      (taking it back is attach again)
error(tab, 1)         it is gone: forget it
the link drops        keep every screen. Reconnect, hello, and for each tab you showed:
                      send attach{tab, cols, rows, have = at, ["vt"]}
                      out simply goes on -- or a snapshot comes, and you start from it
the user closes it    detach (it keeps running) or end (it does not): your choice of UI
you quit              bye
```

That is all of it. What you did not write: an emulator inside an emulator,
a passthrough for every escape sequence you support, a second scrollback.

Three things are easy to get wrong:

- **Ack what you have processed**, not what you have received (§7), and
  do ack, before half your window is unacked: a host stops at `window`
  bytes.
- **Read a snapshot at the size it says** (§8 rule 3), then resize.
- **Never take a tab back by yourself** (§8): only on the user's word.

The other end, to test against: `thp-host` (§12.3), over its socket or
`ssh dev thp-host --stdio`. The table above as a program you can run:
`tools/thp_term.py`. And when yours shows a tab, `thp-check --terminal`
is the host that says whether it keeps the rules. A host is the same
exercise from the other side, and `tools/thp_host.cpp` is one, whole, to
read before you write.

## Appendix E. Changes since draft 2

Nothing on the wire was removed or renumbered: a draft 2 peer and a draft
3 peer talk.

- **`hello.version` is 2** (§4.4), and says what a peer may rely on. The
  in-band question keeps its own number (§4.2).
- **One terminal per tab** (§8). Draft 2's shared tab (one size owner,
  the others cropped or padded) is gone; no host built it. `attach` takes
  a tab, and the terminal that had it is sent `error` 5.
- **Output is drawn for a size** (§8). A host resumes only within one
  size; a snapshot says the size it is made for; a terminal reads it at
  that size. Draft 2 required a resume whenever the bytes were held,
  which put output drawn for one window on the screen of another.
- **`sized` (0x0a) is a size mark** in a tab's stream (§8.1), for a
  terminal that asks. It was draft 2's notice of whose size a shared tab
  had, and lost its third field with that meaning.
- **`error` codes are a table** (§5.4); draft 2 left them to the text.
- **The terminal speaks first** on a direct link (§4.1), and `open` is
  said not to attach (§5).
- **Flow**: a host may skip ahead only once the terminal has acked where
  its stream last started (§7). Draft 2 let a host send a terminal that
  had stopped reading one snapshot after another. And a terminal's acks
  have a bound: half its window, where draft 2 said only that it acks. A
  terminal acks a snapshot's `at` once it has processed it: the first
  text of this draft said no ack was owed for a snapshot, which left a
  tab standing for good when its program ran past the screen before any
  output could follow it. And a host is told to bound what it has on its
  way by what the link carries, with `ping` as a mark in its stream: the
  window alone left a key's echo seconds behind another tab's flood on a
  slow link.
- **In-band links** gained the rules a tty needs (§2.2): the host owns
  its tty, and a terminal stops sending on a link that has gone quiet.
- **Relays are one hop** (§11). Draft 2 had places compose (`dev/pi`),
  which let two relays that reach each other list each other's copies
  without end. A relay ignores a tab that arrives with a place. And a
  relay may reach a host by more than one link, with what moving a tab
  between them takes (nothing new on the wire).
- **Type numbers `0x80–0xbf` are registered** (§3, Appendix C).
- **Proof**: test vectors, a checker for hosts and one for terminals, a
  reference host with no emulator and a reference terminal with no
  screen (§12.3), and a status table (§15).

## Appendix F. Numbers

Defaults, where the text gives one. All but the first two are advice.

| what | value | § |
|---|---|---|
| frame header | 13 bytes: `len:u32` `type:u8` `tab:u64` | 3 |
| in-band part | 3072 frame bytes (4096 base64 characters) per APC string | 2.2 |
| largest frame a side must take | 1 MiB, more if it says `max=` | 3 |
| longest list | 65536 elements | 3 |
| `hello` deadline | 5 s | 4.1 |
| in-band: wait for the answer | 1 s | 4.2 |
| in-band: the host says something every | 2 s | 2.2 |
| in-band: a terminal stops sending after silence of | 5 s | 2.2 |
| flow window, if `window=` is absent | 1 MiB | 7 |
| keys typed before a reattach are never re-sent if older than | 1 s | 5.2 |
| `ping` when quiet for | 5 s; dead after 15 s | 7.1 |
| channel credit | 256 KiB | 13.5 |
| a terminal checkpoints | every 1 MiB, after 1–2 s idle, after a `size`, before `detach` | 6 |
| a restoring host writes | every 30 s while printing, 2 s after a change | 6.1 |

