# The Tab Hosting Protocol (THP)

Draft 1. Status: proposal. Reference code: `toe/thp/thp.hpp` (the messages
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
| `list<T>` | `n:u32` then `n` × `T` |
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
state   := 0 free | 1 shown elsewhere | 2 ended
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
    rebooted), rather than mistaking new tabs for old ones.
  - `relay`: the host relays other places (§11) and honours `open.place`.
  - `x-<vendor>-<name>`: extensions.

### 5.1 A tab's life, as types

Each tab, per link, is in exactly one state. Only the listed frames are
legal in each state. A frame that is not legal is dropped, and an `error`
MAY be sent.

```
            open/opened ─┐            ┌─ ended ──► Gone(code)
                         ▼            │
  Listed ── attach ──► Shown(at) ─────┤
     ▲                  │  out  in  size  sized  ack  checkpoint  meta
     └──── detach ──────┘
                        └─ end ──► (host hangs up) ──► ended ──► Gone
```

- `Listed`: the tab is in `tabs`, and no `out` flows for it on this link.
- `Shown(at)`: the host sends `snapshot(at)` (if needed), then `out` frames
  whose bytes continue from offset `at`, with no gap or overlap. This holds
  until `detach`, `ended`, or the link closes.
- `Gone`: terminal. The id is never reused by that host.

Closing a link, through `bye` or a crash, detaches every tab shown on it.
**It never ends them.** The only things that end a tab are `end`, or the
program exiting.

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
  late `rm` is worse than a lost one.

## 12. Conformance

| level | host | terminal |
|---|---|---|
| **1. Show** | `hello` `tabs` `attach` `out` `in` `size` `detach` `end` `ended`, `vt` snapshots | `hello`, show `Listed` tabs, attach, `in`, `size`, `end` |
| **2. Resume** | keep output and honour `have` | remember offsets and reattach with `have` |
| **3. Keep** | `checkpoint` in caps | send `checkpoint` |
| **4. Arrange** | `layout` | send and restore `layout` |
| **In-band** | §4.2 discovery | §4.2, plus consent, plus key |

A minimal level 1+2+3 host has no emulator: it is ptys, a ring buffer per
tab, and this framing.

`hand keep` (the reference host) meets levels 1–4. toe gives any host the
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
  in mosh's spirit.
- **Session restore in Windows Terminal or iTerm2:** it brings back text,
  not the running programs.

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
