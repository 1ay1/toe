// SPDX-License-Identifier: MIT
//
// Inline pictures, protocol conformance: kitty graphics (APC _G) in full,
// sixel, and iTerm2's OSC 1337 File=.
//
// toe handles the PROTOCOL -- transmit, store, place, delete, animate, scroll
// -- and leaves decoding to the host. What's tested is that bookkeeping and
// the replies a client sees, against kitty's spec
// (https://sw.kovidgoyal.net/kitty/graphics-protocol/).

#include "toe/core/target.hpp"
#include "toe/term/update.hpp"

#include <cstdio>
#include <fstream>
#include <string>
#include <string_view>

#if TOE_OS_POSIX
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

using namespace toe;

static int failures = 0;

static void expect(bool cond, const char *what) {
    std::printf("%s %s\n", cond ? "ok  " : "FAIL", what);
    if (!cond) ++failures;
}

static void expect_eq(std::uint64_t got, std::uint64_t want, const char *what) {
    if (got != want) {
        std::printf("FAIL %s\n       got  %llu\n       want %llu\n", what, static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
        ++failures;
    } else {
        std::printf("ok   %s\n", what);
    }
}

static void expect_str(const std::string &got, const std::string &want, const char *what) {
    if (got != want) {
        std::string g, w;
        for (char c : got) g += c == '\x1b' ? std::string("\\e") : std::string(1, c);
        for (char c : want) w += c == '\x1b' ? std::string("\\e") : std::string(1, c);
        std::printf("FAIL %s\n       got  %s\n       want %s\n", what, g.c_str(), w.c_str());
        ++failures;
    } else {
        std::printf("ok   %s\n", what);
    }
}

static std::string b64(std::string_view in) {
    static constexpr char kT[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    unsigned v = 0;
    int bits = 0;
    for (unsigned char c : in) {
        v = (v << 8) | c;
        bits += 8;
        while (bits >= 6) { o += kT[(v >> (bits - 6)) & 63]; bits -= 6; }
    }
    if (bits) o += kT[(v << (6 - bits)) & 63];
    while (o.size() % 4) o += '=';
    return o;
}

// Feed bytes; return what the terminal answered.
static std::string feed(term::Model &m, std::string_view s) {
    std::string r;
    for (const auto &c : term::feed_output(m, s))
        if (const auto *w = std::get_if<WriteChild>(&c)) r += w->bytes;
    return r;
}
static std::string apc(term::Model &m, const std::string &ctl, const std::string &payload = {}) {
    return feed(m, "\x1b_G" + ctl + (payload.empty() ? "" : ";" + payload) + "\x1b\\");
}
static std::string ok(const std::string &keys) { return "\x1b_G" + keys + ";OK\x1b\\"; }

// RGB / RGBA pixels, all one colour
static std::string rgb(int w, int h, int r, int g, int b) {
    std::string s;
    for (int i = 0; i < w * h; ++i) { s += char(r); s += char(g); s += char(b); }
    return s;
}
static std::string rgba(int w, int h, int r, int g, int b, int a) {
    std::string s;
    for (int i = 0; i < w * h; ++i) { s += char(r); s += char(g); s += char(b); s += char(a); }
    return s;
}

struct Term {
    term::Config cfg;
    term::Model m;
    explicit Term(int cols = 20, int rows = 6) : m{cfg, Extent{cols, rows}} { m.screen.set_cell_size(8, 16); }
    const term::Graphics &g() const { return m.screen.graphics(); }
    std::vector<term::PictureDraw> draws() const { return m.screen.picture_draws(); }
    int row() const { return m.screen.cursor().row.get(); }
    int col() const { return m.screen.cursor().col.get(); }
};

static const char *kPH = "\xF4\x8E\xBB\xAE";   // U+10EEEE

// Pictures ride with their text: wherever a resize puts the line a picture
// was placed on, the picture goes too. The line is marked with `mark` in its
// first column; both are compared as absolute rows (history + screen).
static std::int64_t abs_row_of(const term::Screen &s, char32_t mark) {
    const std::int64_t total = s.history_rows() + s.size().rows;
    for (std::int64_t r = 0; r < total; ++r) {
        const auto cells = s.abs_row_cells(r);
        if (!cells.empty() && cells[0].cp == mark) return r;
    }
    return -1;
}
static bool picture_on(const Term &t, char32_t mark, std::uint32_t image_id) {
    for (const auto &p : t.g().placements())
        if (p.image_id == image_id) {
            const std::int64_t at = t.m.screen.history_rows() + p.row;
            const std::int64_t want = abs_row_of(t.m.screen, mark);
            if (at != want) std::printf("       picture %u at abs row %lld, its line at %lld\n", image_id,
                                        static_cast<long long>(at), static_cast<long long>(want));
            return at == want;
        }
    std::printf("       picture %u is gone\n", image_id);
    return false;
}

static void pictures_follow_their_lines() {
    const std::string pix = b64(rgb(8, 32, 9, 9, 9));   // 1 x 2 cells
    {   // the primary reflows: a long line above re-wraps, the line moves
        Term t{20, 8};
        feed(t.m, std::string(30, 'a') + "\r\nM");
        apc(t.m, "a=T,i=1,f=24,s=8,v=32,C=1,q=2", pix);
        feed(t.m, "\r\nafter\r\n");
        expect(picture_on(t, U'M', 1), "placed on its line");
        t.m.screen.resize(Extent{10, 8});
        expect(picture_on(t, U'M', 1), "narrower: the line above takes a row more, the picture follows");
        t.m.screen.resize(Extent{40, 8});
        expect(picture_on(t, U'M', 1), "wider: the line above takes one row, the picture follows");
        t.m.screen.resize(Extent{40, 4});
        expect(picture_on(t, U'M', 1), "shorter: lines go to the history, the picture with them");
        t.m.screen.resize(Extent{13, 9});
        expect(picture_on(t, U'M', 1), "narrower and taller at once");
    }
    {   // a picture already in the history, and the view scrolled back to it
        Term t{20, 6};
        feed(t.m, std::string(45, 'b') + "\r\nH");
        apc(t.m, "a=T,i=2,f=24,s=8,v=32,C=1,q=2", pix);
        for (int i = 0; i < 30; ++i) feed(t.m, "\r\nline");
        t.m.screen.scroll(28);
        t.m.screen.resize(Extent{11, 6});
        expect(picture_on(t, U'H', 2), "in the history, scrolled back: a resize keeps it on its line");
        t.m.screen.resize(Extent{33, 7});
        expect(picture_on(t, U'H', 2), "...and again, the other way");
        t.m.screen.set_max_history(5);
        expect(t.g().placements().empty(), "a smaller scrollback cap takes the pictures on the lines it drops");
    }
    {   // resized while the alternate screen is up: the primary reflows when
        // it comes back, its pictures with it
        Term t{20, 8};
        feed(t.m, std::string(30, 'c') + "\r\nP");
        apc(t.m, "a=T,i=3,f=24,s=8,v=32,C=1,q=2", pix);
        feed(t.m, "\x1b[?1049h");
        t.m.screen.resize(Extent{9, 8});
        feed(t.m, "\x1b[?1049l");
        expect(picture_on(t, U'P', 3), "resized on the alternate screen: the primary's picture follows its line");
    }
    {   // the alternate screen's own pictures, through its crop
        Term t{20, 8};
        feed(t.m, "\x1b[?1049h\x1b[6;1HA");
        apc(t.m, "a=T,i=4,f=24,s=8,v=32,C=1,q=2", pix);
        t.m.screen.resize(Extent{20, 5});
        expect(picture_on(t, U'A', 4), "the alternate screen shorter: its picture stays on its row's text");
        t.m.screen.resize(Extent{14, 9});
        expect(picture_on(t, U'A', 4), "the alternate screen taller and narrower");
    }
}
static std::string dia(int n) {                // the n-th row/column diacritic
    static const char32_t k[] = {0x0305, 0x030D, 0x030E, 0x0310, 0x0312};
    const char32_t c = k[n];
    std::string s;
    s += char(0xC0 | (c >> 6));
    s += char(0x80 | (c & 0x3F));
    return s;
}

int main() {
    // ── transmit, put, replace, refuse; replies ──
    {
        Term t;
        expect_str(apc(t.m, "a=t,i=1,f=32,s=2,v=2", b64(rgba(2, 2, 255, 255, 255, 255))), ok("i=1"), "a=t answers OK");
        expect(t.g().image(1) != nullptr && t.g().placements().empty(), "a=t stores without displaying");
        expect_str(apc(t.m, "a=p,i=1,p=7"), ok("i=1,p=7"), "a=p answers with the placement id");
        apc(t.m, "a=p,i=1,p=7");
        expect(t.g().placements().size() == 1, "the same placement id replaces");
        apc(t.m, "a=p,i=1,q=1");
        apc(t.m, "a=p,i=1,q=1");
        expect(t.g().placements().size() == 3, "no placement id: a placement each time");
        const std::string r = apc(t.m, "a=p,i=99,p=1");
        expect(r.starts_with("\x1b_Gi=99,p=1;ENOENT:"), "an unknown image: ENOENT");
        expect(apc(t.m, "a=p,i=99,q=2").empty(), "q=2 silences errors");
        expect(apc(t.m, "a=t,i=2,q=1,f=24,s=1,v=1", "AAAA").empty(), "q=1 silences OK");
        expect(apc(t.m, "a=T,f=24,s=1,v=1", "AAAA").empty(), "no i, no I: no reply");
        expect(apc(t.m, "a=t,i=3,I=4,f=24,s=1,v=1", "AAAA").starts_with("\x1b_Gi=3,I=4;EINVAL"), "both i and I: EINVAL");
        expect(apc(t.m, "a=t,i=5,f=24,s=2,v=2", b64("abc")).starts_with("\x1b_Gi=5;ENODATA"), "short data: ENODATA");
        expect(apc(t.m, "a=t,i=5,f=7,s=1,v=1", "AAAA").starts_with("\x1b_Gi=5;EINVAL"), "an unknown format: EINVAL");
        expect(apc(t.m, "a=t,i=5,x=abc").starts_with("\x1b_Gi=5;EINVAL"), "a malformed value: EINVAL");
        // retransmitting an id drops its placements
        apc(t.m, "a=t,i=1,f=24,s=1,v=1,q=2", "AAAA");
        expect(t.g().placements().size() == 1, "retransmitting an id removes its placements");
    }

    // ── image numbers ──
    {
        Term t;
        expect_str(apc(t.m, "a=T,I=13,f=24,s=1,v=1", "AAAA"), ok("i=2147483648,I=13"), "I=: the terminal picks the id");
        expect_str(apc(t.m, "a=t,I=13,f=24,s=1,v=1", "AAAA"), ok("i=2147483649,I=13"), "the same number: a new image");
        apc(t.m, "a=p,I=13,q=2");
        expect(t.g().placements().size() == 2 && t.g().placements()[1].image_id == 2147483649u,
               "I= refers to the newest image with the number");
        apc(t.m, "a=d,d=N,I=13");
        expect(t.g().image(2147483649u) == nullptr && t.g().image(2147483648u) != nullptr, "d=N: the newest with the number");
    }

    // ── chunked transmission ──
    {
        Term t;
        const std::string data = b64(rgba(2, 2, 1, 2, 3, 255));   // 24 chars
        feed(t.m, "\x1b[2;3H");
        apc(t.m, "a=T,i=10,f=32,s=2,v=2,m=1", data.substr(0, 12));
        expect(t.g().image(10) == nullptr, "nothing is shown until the last chunk");
        feed(t.m, "\x1b[4;5H");
        const std::string r = apc(t.m, "m=0", data.substr(12));
        expect_str(r, ok("i=10"), "the last chunk answers");
        expect(t.g().image(10) != nullptr && t.g().image(10)->rgba[2] == 3, "chunks join into the image");
        expect(t.g().placements().size() == 1 && t.g().placements()[0].row == 3 && t.g().placements()[0].col == 4,
               "displayed where the cursor was at the last chunk");
        // a delete in the middle abandons the upload
        apc(t.m, "a=t,i=11,f=32,s=2,v=2,m=1", data.substr(0, 12));
        apc(t.m, "a=d,d=i,i=99");
        apc(t.m, "m=0", data.substr(12));
        expect(t.g().image(11) == nullptr, "a delete aborts a chunked upload");
    }

    // ── queries and feature queries ──
    {
        Term t;
        expect_str(apc(t.m, "a=q,i=31,s=1,v=1,f=24", "AAAA"), ok("i=31"), "a=q answers OK");
        expect(t.g().image(31) == nullptr, "a=q stores nothing");
        expect_str(apc(t.m, "a=q,i=31,e=T,U=1,C=1"), ok("i=31,e=T,C=1,U=1"), "e=T reports U=1 and C=1");
        expect_str(apc(t.m, "a=q,i=32,e=f,r=1,X=1"), ok("i=32,e=f,X=1,r=1"), "e=f reports frame editing and overwrite");
        expect_str(apc(t.m, "a=q,i=33,e=T,f=8,t=s"), ok("i=33,e=T,f=8,t=s"), "e=T: indexed formats, shared memory");
        expect_str(apc(t.m, "a=q,i=34,e=a,s=3,v=2"), ok("i=34,e=a,s=3,v=2"), "e=a: animation control");
        expect_str(apc(t.m, "a=q,i=35,e=c,C=1"), ok("i=35,e=c,C=1"), "e=c: composition");
        expect_str(apc(t.m, "a=q,i=36,e=d,d=Z"), ok("i=36,e=d,d=Z"), "e=d: deletes");
        expect_str(apc(t.m, "a=q,i=37,e=T,f=7,C=2"), ok("i=37,e=T"), "unsupported values are left out");
        expect_str(apc(t.m, "a=q,i=38,e=Z"), ok("i=38"), "an unknown action: no e");
    }

    // ── palette-indexed images ──
    {
        Term t;
        std::string idx = {char(1), char(248)};
        apc(t.m, "a=t,i=40,f=8,s=2,v=1,q=2", b64(idx));
        std::array<Rgb, 256> cols{};
        cols[1] = Rgb{10, 20, 30};
        cols[248] = Rgb{1, 2, 3};
        t.m.screen.set_picture_colors(cols);
        const auto *img = t.g().image(40);
        expect(img && img->rgba == std::vector<std::uint8_t>{10, 20, 30, 255, 1, 2, 3, 255}, "f=8 takes the theme's colours");
        std::string ia = {char(1), char(128), char(248), char(0)};
        apc(t.m, "a=t,i=41,f=16,s=2,v=1,q=2", b64(ia));
        img = t.g().image(41);
        expect(img && img->rgba[3] == 128 && img->rgba[7] == 0 && img->rgba[4] == 1, "f=16 carries alpha");
        cols[1] = Rgb{99, 98, 97};
        const auto v0 = t.g().image(40)->version;
        t.m.screen.set_picture_colors(cols);
        expect(t.g().image(40)->rgba[0] == 99 && t.g().image(40)->version != v0, "a theme change repaints them");
        expect(apc(t.m, "a=f,i=40,f=24,s=1,v=1", "AAAA").find("EINVAL") != std::string::npos, "indexed images do not animate");
    }

    // ── transmission media ──
#if TOE_OS_POSIX
    {
        Term t;
        const std::string path = "/tmp/toe-graphics-test-" + std::to_string(getpid()) + ".rgba";
        {
            std::ofstream f(path, std::ios::binary);
            f << rgba(1, 1, 1, 2, 3, 4) << rgba(1, 1, 5, 6, 7, 8);
        }
        expect_str(apc(t.m, "a=t,i=50,t=f,f=32,s=2,v=1", b64(path)), ok("i=50"), "t=f reads a file");
        expect(t.g().image(50) && t.g().image(50)->rgba[4] == 5, "the file's pixels");
        apc(t.m, "a=t,i=51,t=f,f=32,s=1,v=1,S=4,O=4", b64(path));
        expect(t.g().image(51) && t.g().image(51)->rgba[0] == 5, "S= and O= read a part");
        expect(access(path.c_str(), F_OK) == 0, "t=f leaves the file");
        expect_str(apc(t.m, "a=t,i=52,t=t,f=32,s=2,v=1", b64(path)), ok("i=52"), "t=t reads a temp file");
        expect(access(path.c_str(), F_OK) == 0, "t=t keeps a file without tty-graphics-protocol in its path");
        std::remove(path.c_str());
        const std::string tmp = "/tmp/tty-graphics-protocol-toe-" + std::to_string(getpid());
        { std::ofstream f(tmp, std::ios::binary); f << rgba(1, 1, 9, 9, 9, 9); }
        apc(t.m, "a=t,i=53,t=t,f=32,s=1,v=1,q=2", b64(tmp));
        expect(t.g().image(53) != nullptr && access(tmp.c_str(), F_OK) != 0, "t=t deletes a protocol temp file");
        const std::string bad = "\x1b_Gi=54;EBADF:Failed to read image file\x1b\\";
        expect_str(apc(t.m, "a=t,i=54,t=f,f=32,s=1,v=1", b64("/proc/self/status")), bad, "/proc is refused");
        expect_str(apc(t.m, "a=t,i=54,t=f,f=32,s=1,v=1", b64("/nonexistent/x")), bad, "a missing file: the same answer");
        expect_str(apc(t.m, "a=t,i=54,t=f,f=32,s=1,v=1", b64("/dev/null")), bad, "a device: the same answer");
        expect_str(apc(t.m, "a=t,i=54,t=f,f=32,s=1,v=1", b64("/tmp")), bad, "a directory: the same answer");
        const std::string shm = "/toe-gfx-" + std::to_string(getpid());
        const int fd = shm_open(shm.c_str(), O_CREAT | O_RDWR, 0600);
        if (fd >= 0) {
            const std::string px = rgba(1, 1, 7, 7, 7, 255);
            (void)!ftruncate(fd, static_cast<off_t>(px.size()));
            (void)!write(fd, px.data(), px.size());
            close(fd);
            expect_str(apc(t.m, "a=t,i=55,t=s,f=32,s=1,v=1", b64(shm)), ok("i=55"), "t=s reads shared memory");
            expect(t.g().image(55) && t.g().image(55)->rgba[0] == 7, "the shared memory's pixels");
            const int again = shm_open(shm.c_str(), O_RDONLY, 0);
            expect(again < 0, "t=s unlinks the object");
            if (again >= 0) { close(again); shm_unlink(shm.c_str()); }
        }
    }
#endif

    // ── layout: c, r, X, Y ──
    {
        Term t;
        apc(t.m, "a=T,i=60,p=1,f=24,s=16,v=8,c=4,C=1,q=2", b64(rgb(16, 8, 1, 1, 1)));
        auto d = t.draws();
        expect(d.size() == 1 && d[0].width == 32 && d[0].height == 16, "c= alone: the height follows the aspect");
        apc(t.m, "a=p,i=60,p=1,c=4,r=4,C=1,q=2");
        d = t.draws();
        expect(d.size() == 1 && d[0].width == 32 && d[0].height == 16 && d[0].y == 24 && d[0].x == 0,
               "c= and r=: letterboxed, centred");
        apc(t.m, "a=p,i=60,p=1,X=3,Y=5,C=1,q=2");
        d = t.draws();
        expect(d.size() == 1 && d[0].x == 3 && d[0].y == 5 && d[0].width == 16, "X= Y=: offsets inside the cell");
        apc(t.m, "a=p,i=60,p=1,x=4,y=2,w=8,h=4,C=1,q=2");
        d = t.draws();
        expect(d.size() == 1 && d[0].src_x == 4 && d[0].src_y == 2 && d[0].src_w == 8 && d[0].width == 8,
               "x y w h: a source rectangle");
        apc(t.m, "a=p,i=60,p=1,z=-1,C=1,q=2");
        expect(t.draws()[0].layer == term::PictureDraw::Layer::under_text, "z<0: under the text");
        apc(t.m, "a=p,i=60,p=1,z=-1073741825,C=1,q=2");
        expect(t.draws()[0].layer == term::PictureDraw::Layer::under_backgrounds, "z<INT32_MIN/2: under the backgrounds");
    }

    // ── cursor movement ──
    {
        Term t;
        apc(t.m, "a=T,i=2,f=24,s=4,v=4", b64(rgb(4, 4, 1, 1, 1)));
        expect(t.col() == 1 && t.row() == 0, "a=T: right by the picture's columns");
        feed(t.m, "\x1b[2;3H");
        apc(t.m, "a=T,i=4,f=24,s=24,v=40", b64(rgb(24, 40, 1, 1, 1)));
        expect(t.col() == 5 && t.row() == 3, "a 3x3-cell picture: right 3, down 2");
        feed(t.m, "\x1b[1;1H");
        apc(t.m, "a=p,i=4,C=1");
        expect(t.col() == 0 && t.row() == 0, "C=1 leaves the cursor");
        apc(t.m, "a=p,i=4,U=1,c=2,r=2");
        expect(t.col() == 0 && t.row() == 0, "a virtual placement leaves the cursor");
        feed(t.m, "\x1b[1;19H");
        apc(t.m, "a=p,i=4");
        expect(t.col() == 0 && t.row() == 3, "past the right edge: the next line");
    }

    // ── relative placements ──
    {
        Term t;
        apc(t.m, "a=t,i=71,f=24,s=1,v=1,q=2", "AAAA");
        feed(t.m, "\x1b[3;4H");
        apc(t.m, "a=T,i=70,p=1,f=24,s=1,v=1,C=1,q=2", "AAAA");
        feed(t.m, "\x1b[1;1H");
        expect_str(apc(t.m, "a=p,i=71,p=2,P=70,Q=1,H=2,V=1"), ok("i=71,p=2"), "a relative placement");
        expect(t.col() == 0 && t.row() == 0, "a relative placement does not move the cursor");
        bool at = false;
        for (const auto &d : t.draws())
            if (d.row == 3 && d.col == 5) at = true;
        expect(at, "it sits H, V cells from its parent");
        expect(apc(t.m, "a=p,i=71,p=3,P=70,Q=9").starts_with("\x1b_Gi=71,p=3;ENOPARENT"), "no such parent: ENOPARENT");
        expect(apc(t.m, "a=p,i=71,p=4,U=1,P=70,Q=1").starts_with("\x1b_Gi=71,p=4;EINVAL"), "a virtual one cannot be relative");
        // a cycle
        apc(t.m, "a=T,i=72,p=1,f=24,s=1,v=1,C=1,q=2", "AAAA");
        apc(t.m, "a=T,i=73,p=1,P=72,Q=1,f=24,s=1,v=1,q=2", "AAAA");
        expect(apc(t.m, "a=p,i=72,p=1,P=73,Q=1").starts_with("\x1b_Gi=72,p=1;ECYCLE"), "a cycle: ECYCLE");
        // too deep
        apc(t.m, "a=T,i=200,p=1,f=24,s=1,v=1,C=1,q=2", "AAAA");
        std::string deep;
        for (int i = 201; i < 230; ++i)
            deep += apc(t.m, "a=T,i=" + std::to_string(i) + ",p=1,P=" + std::to_string(i - 1) + ",Q=1,f=24,s=1,v=1", "AAAA");
        expect(deep.find("ETOODEEP") != std::string::npos, "a long chain: ETOODEEP");
        expect(deep.find("ETOODEEP") > deep.find("i=208,p=1;OK"), "chains of 8 are allowed");
        // the parent goes: so do its children, and their images
        apc(t.m, "a=d,d=i,i=70");
        expect(t.g().image(71) == nullptr, "deleting a parent takes the relative placement and its image");
    }

    // ── deleting ──
    {
        Term t;
        apc(t.m, "a=t,i=90,f=24,s=8,v=16,q=2", b64(rgb(8, 16, 1, 1, 1)));
        apc(t.m, "a=t,i=91,f=24,s=8,v=16,q=2", b64(rgb(8, 16, 1, 1, 1)));
        feed(t.m, "\x1b[1;1H");
        apc(t.m, "a=p,i=90,p=1,C=1,q=2");
        feed(t.m, "\x1b[3;6H");
        apc(t.m, "a=p,i=90,p=2,z=5,C=1,q=2");
        feed(t.m, "\x1b[5;11H");
        apc(t.m, "a=p,i=91,p=1,C=1,q=2");
        apc(t.m, "a=p,i=91,p=9,U=1,c=1,r=1,q=2");
        expect(t.g().placements().size() == 4, "four placements");
        apc(t.m, "a=d,d=p,x=6,y=3");
        expect(t.g().placements().size() == 3, "d=p: the one at that cell");
        apc(t.m, "a=d,d=y,y=1");
        expect(t.g().placements().size() == 2 && t.g().image(90) != nullptr, "d=y: the row's, image kept");
        apc(t.m, "a=d,d=x,x=11");
        expect(t.g().placements().size() == 1 && t.g().placements()[0].is_virtual, "d=x: the column's, not the virtual one");
        apc(t.m, "a=d");
        expect(t.g().placements().size() == 1, "d=a leaves virtual placements");
        apc(t.m, "a=d,d=i,i=91");
        expect(t.g().placements().empty() && t.g().image(91) != nullptr, "d=i: placements only");
        apc(t.m, "a=d,d=I,i=91");
        expect(t.g().image(91) == nullptr, "d=I frees the image");
        apc(t.m, "a=p,i=90,z=3,C=1,q=2");
        apc(t.m, "a=p,i=90,z=4,C=1,q=2");
        apc(t.m, "a=d,d=z,z=3");
        expect(t.g().placements().size() == 1 && t.g().placements()[0].z == 4, "d=z: by z-index");
        apc(t.m, "a=d,d=c");
        expect(t.g().placements().empty(), "d=c: under the cursor");
        apc(t.m, "a=t,i=95,f=24,s=1,v=1,q=2", "AAAA");
        apc(t.m, "a=t,i=96,f=24,s=1,v=1,q=2", "AAAA");
        apc(t.m, "a=d,d=R,x=90,y=95");
        expect(t.g().image(90) == nullptr && t.g().image(95) == nullptr && t.g().image(96) != nullptr, "d=R: an id range");
        apc(t.m, "a=T,f=24,s=1,v=1,C=1", "AAAA");
        expect(t.g().images().size() == 2, "an anonymous picture");
        apc(t.m, "a=d,d=a");
        expect(t.g().images().size() == 1, "an anonymous image goes with its last placement");
    }

    // ── scrolling, clearing, the alternate screen ──
    pictures_follow_their_lines();
    {
        Term t;
        feed(t.m, "\x1b[6;1H");
        apc(t.m, "a=T,i=1,f=24,s=8,v=16,C=1,q=2", b64(rgb(8, 16, 1, 1, 1)));
        feed(t.m, "\n");
        expect(t.g().placements()[0].row == 4 && t.draws().size() == 1 && t.draws()[0].row == 4, "a scroll carries it up");
        feed(t.m, std::string(10, '\n'));
        expect(t.g().placements()[0].row == -6 && t.draws().empty(), "into the history, out of view");
        t.m.screen.scroll(6);
        expect(t.draws().size() == 1 && t.draws()[0].row == 0, "scrolling back shows it again");
        t.m.screen.scroll(-100);
        // margins: rows 2..4 (1-based)
        Term u;
        apc(u.m, "a=t,i=2,f=24,s=8,v=32,q=2", b64(rgb(8, 32, 1, 1, 1)));
        apc(u.m, "a=t,i=3,f=24,s=8,v=16,q=2", b64(rgb(8, 16, 1, 1, 1)));
        feed(u.m, "\x1b[2;4r\x1b[2;1H");
        apc(u.m, "a=p,i=2,C=1,q=2");   // rows 1..2 (0-based)
        feed(u.m, "\x1b[6;3H");
        apc(u.m, "a=p,i=3,C=1,q=2");   // row 5, outside the region
        feed(u.m, "\x1b[4;1H\n");      // the region scrolls up one
        auto d = u.draws();
        bool clipped = false, outside = false;
        for (const auto &x : d) {
            if (x.row == 1 && x.height == 16 && x.src_y == 16 && x.src_h == 16) clipped = true;
            if (x.row == 5) outside = true;
        }
        expect(clipped, "a margin scroll clips a picture at the region's top");
        expect(outside, "a picture outside the region stays");
        feed(u.m, "\n");
        expect(u.g().placements().size() == 1, "scrolled wholly out of the region: gone");
        // ED 2
        Term v;
        apc(v.m, "a=T,i=5,f=24,s=1,v=1,C=1,q=2", "AAAA");
        feed(v.m, "\x1b[2J");
        expect(v.g().placements().empty() && v.g().image(5) != nullptr, "ED 2 clears the pictures, keeps the image");
        apc(v.m, "a=p,i=5,C=1,q=2");
        feed(v.m, "\x1b[H\x1b[J");
        expect(v.g().placements().size() == 1, "ED 0 from home does not");
        feed(v.m, "\x1b[?1049h");
        expect(v.g().placements().empty() && v.g().image(5) == nullptr, "the alternate screen has its own pictures");
        apc(v.m, "a=T,i=6,f=24,s=1,v=1,C=1,q=2", "AAAA");
        feed(v.m, "\x1b[?1049l");
        expect(v.g().placements().size() == 1 && v.g().image(5) != nullptr && v.g().image(6) == nullptr,
               "back on the primary: its pictures");
        feed(v.m, "\x1b" "c");
        expect(!v.g().has_images(), "RIS drops everything");
    }

    // ── animation ──
    {
        Term t;
        apc(t.m, "a=T,i=100,f=24,s=1,v=1,C=1,q=2", b64(rgb(1, 1, 255, 0, 0)));
        apc(t.m, "a=f,i=100,f=24,z=50,q=2", b64(rgb(1, 1, 0, 255, 0)));
        const auto *img = t.g().image(100);
        expect(img && img->frames.size() == 2, "a=f adds a frame");
        expect(!t.m.screen.tick_animations(1000) && t.m.screen.next_animation_deadline() == 0, "stopped until told to run");
        apc(t.m, "a=a,i=100,s=3,r=1,z=30,q=2");
        expect(t.m.screen.next_animation_deadline() == 1, "running: due at once");
        expect(!t.m.screen.tick_animations(1000), "the first tick starts the clock");
        expect_eq(t.m.screen.next_animation_deadline(), 1030, "the root frame's gap");
        expect(t.m.screen.tick_animations(1030) && t.g().image(100)->current == 1 && t.g().image(100)->rgba[1] == 255,
               "the next frame");
        expect_eq(t.m.screen.next_animation_deadline(), 1080, "its gap, from the deadline");
        expect(t.m.screen.tick_animations(1085) && t.g().image(100)->current == 0, "and round again");
        // no drift: late ticks don't stretch the loop
        int flips = 0;
        for (std::uint64_t ms = 1115; ms <= 1115 + 80 * 10; ms += 40)
            if (t.m.screen.tick_animations(ms)) ++flips;
        expect(flips >= 9, "late ticks still flip once a frame");
        // c= current frame, s=1 stop
        apc(t.m, "a=a,i=100,s=1,c=1,q=2");
        expect(t.g().image(100)->current == 0 && !t.g().has_animations(), "s=1 stops; c= picks the frame");
        // loops: v=2 plays once
        apc(t.m, "a=a,i=100,s=3,v=2,q=2");
        for (std::uint64_t ms = 5000; ms < 5400; ms += 10) t.m.screen.tick_animations(ms);
        expect(!t.g().has_animations() && t.g().image(100)->current == 1, "v=2: once through, then it stops");
        // gapless frames are skipped
        apc(t.m, "a=f,i=100,f=24,z=-1,q=2", b64(rgb(1, 1, 0, 0, 255)));
        apc(t.m, "a=f,i=100,f=24,z=40,q=2", b64(rgb(1, 1, 9, 9, 9)));
        apc(t.m, "a=a,i=100,c=2,s=3,v=1,q=2");
        t.m.screen.tick_animations(9000);
        t.m.screen.tick_animations(9050);
        expect(t.g().image(100)->current == 3, "a gapless frame is skipped over");
        // loading: hold the last frame until more come
        apc(t.m, "a=a,i=100,s=2,c=4,q=2");
        t.m.screen.tick_animations(10000);
        t.m.screen.tick_animations(10100);
        expect(t.g().image(100)->current == 3 && t.m.screen.next_animation_deadline() == 0, "s=2 waits at the last frame");
        apc(t.m, "a=f,i=100,f=24,z=40,q=2", b64(rgb(1, 1, 7, 7, 7)));
        t.m.screen.tick_animations(10200);
        t.m.screen.tick_animations(10300);
        expect(t.g().image(100)->current == 4, "and goes on when one arrives");
        // frame editing: base frame, a rect, background, overwrite
        Term u;
        apc(u.m, "a=t,i=7,f=32,s=2,v=1,q=2", b64(rgba(2, 1, 255, 0, 0, 255)));
        apc(u.m, "a=f,i=7,f=32,s=1,v=1,x=1,Y=16711935,q=2", b64(rgba(1, 1, 0, 0, 255, 255)));   // Y = 0x00FF00FF
        const auto *f = u.g().image(7);
        expect(f && f->frames.size() == 2 && f->frames[1].rgba == std::vector<std::uint8_t>{0, 255, 0, 255, 0, 0, 255, 255},
               "a=f: a rect onto a background colour");
        apc(u.m, "a=f,i=7,f=32,s=1,v=1,c=1,q=2", b64(rgba(1, 1, 0, 0, 0, 0)));
        expect(u.g().image(7)->frames[2].rgba[0] == 255, "c=: onto a base frame (a clear pixel blends to nothing)");
        apc(u.m, "a=f,i=7,f=32,s=1,v=1,r=3,X=1,q=2", b64(rgba(1, 1, 0, 0, 0, 0)));
        expect(u.g().image(7)->frames[2].rgba[3] == 0, "r= X=1: overwrites a frame in place");
        apc(u.m, "a=f,i=7,f=32,s=1,v=1,r=2,x=0,q=2", b64(rgba(1, 1, 255, 255, 255, 128)));
        expect(u.g().image(7)->frames[1].rgba[0] > 100 && u.g().image(7)->frames[1].rgba[1] == 255, "r=: alpha blends");
        expect(apc(u.m, "a=f,i=7,f=32,s=1,v=1,x=5", b64(rgba(1, 1, 0, 0, 0, 0))).find("EINVAL") != std::string::npos, "out of bounds: EINVAL");
        expect(apc(u.m, "a=f,i=7,f=32,s=1,v=1,r=9", b64(rgba(1, 1, 0, 0, 0, 0))).find("ENOENT") != std::string::npos, "no such frame: ENOENT");
        // composition
        apc(u.m, "a=c,i=7,r=2,c=3,w=1,h=1,X=1,x=0,C=1,q=2");
        expect(u.g().image(7)->frames[2].rgba[2] == 255 && u.g().image(7)->frames[2].rgba[3] == 255, "a=c copies a rect");
        expect(apc(u.m, "a=c,i=7,r=2,c=2,w=2,h=1").find("EINVAL") != std::string::npos, "overlapping in one frame: EINVAL");
        expect(apc(u.m, "a=c,i=7,r=2,c=3,w=3,h=1").find("EINVAL") != std::string::npos, "out of bounds: EINVAL");
        expect(apc(u.m, "a=c,i=7,r=8,c=3").find("ENOENT") != std::string::npos, "no such frame: ENOENT");
        apc(u.m, "a=d,d=f,i=7");
        expect(u.g().image(7)->frames.empty() && u.g().image(7)->rgba[0] == 255, "d=f: back to the root frame");
    }

    // ── Unicode placeholders ──
    {
        Term t;
        apc(t.m, "a=t,i=42,f=24,s=16,v=32,q=2", b64(rgb(16, 32, 1, 1, 1)));
        apc(t.m, "a=p,i=42,U=1,c=2,r=2,q=2");
        std::string s = "\x1b[38;5;42m";
        s += std::string(kPH) + dia(0) + dia(0) + kPH + dia(0) + dia(1) + "\r\n";
        s += std::string(kPH) + dia(1) + dia(0) + kPH + dia(1) + dia(1) + "\x1b[39m";
        feed(t.m, s);
        auto d = t.draws();
        expect(d.size() == 2, "a 2x2 placeholder: a run per row");
        if (d.size() == 2) {
            expect(d[0].row == 0 && d[0].col == 0 && d[0].width == 16 && d[0].height == 16 && d[0].src_y == 0 &&
                       d[0].src_h == 16, "the top row shows the top half");
            expect(d[1].row == 1 && d[1].src_y == 16 && d[1].src_h == 16, "the bottom row the bottom half");
        }
        // diacritics left out: inherited from the cell to the left
        Term u;
        apc(u.m, "a=t,i=42,f=24,s=24,v=32,q=2", b64(rgb(24, 32, 1, 1, 1)));
        apc(u.m, "a=p,i=42,U=1,c=3,r=2,q=2");
        feed(u.m, "\x1b[38;5;42m" + std::string(kPH) + dia(0) + kPH + kPH + "\r\n" + kPH + dia(1) + kPH + kPH);
        d = u.draws();
        expect(d.size() == 2 && d[0].width == 24 && d[1].src_y == 16, "row diacritics only: columns count on");
        // the third diacritic: the id's top byte; the underline colour: the placement
        Term w;
        apc(w.m, "a=t,i=33554474,f=24,s=8,v=16,q=2", b64(rgb(8, 16, 1, 1, 1)));
        apc(w.m, "a=p,i=33554474,p=1,U=1,c=1,r=1,q=2");
        apc(w.m, "a=p,i=33554474,p=2,U=1,c=2,r=2,q=2");
        feed(w.m, "\x1b[38;5;42m\x1b[58;5;2m" + std::string(kPH) + dia(0) + dia(0) + dia(2));
        d = w.draws();
        expect(d.size() == 1 && d[0].height == 16 && d[0].width == 8 && d[0].src_h == 8,
               "id's high byte and the placement from the underline colour");
        // a relative placement on a virtual parent
        apc(w.m, "a=t,i=9,f=24,s=1,v=1,q=2", "AAAA");
        apc(w.m, "a=p,i=9,p=1,P=33554474,Q=2,H=3,q=2");
        bool rel = false;
        for (const auto &x : w.draws())
            if (x.image == w.g().image(9)->key && x.row == 0 && x.col == 3) rel = true;
        expect(rel, "relative to a virtual placement: from its placeholder cells");
        // no image: nothing drawn, and the placeholder cells stay text
        Term z;
        feed(z.m, "\x1b[38;5;7m" + std::string(kPH) + dia(0) + dia(0));
        expect(z.draws().empty(), "a placeholder naming no image draws nothing");
    }

    // ── sixel ──
    {
        Term t;
        feed(t.m, "\x1bP0;1q\"1;1;4;6#1;1;120;50;100#1~~~~\x1b\\");
        const auto &p = t.g().placements();
        const auto *img = p.empty() ? nullptr : t.g().image_by_key(p[0].image);
        expect(img && img->rgba[0] == 255 && img->rgba[1] == 0 && img->rgba[2] == 0, "HLS: hue 120 is red (DEC's wheel)");
        Term u;
        feed(u.m, "\x1bPq\"1;1;4;12#0;2;0;0;100#1;2;100;0;0#1~~~~\x1b\\");
        img = u.g().placements().empty() ? nullptr : u.g().image_by_key(u.g().placements()[0].image);
        expect(img && img->height == 12, "raster attributes size the image");
        const std::size_t o = (8 * 4 + 0) * 4;
        expect(img && img->rgba[o + 2] == 255 && img->rgba[o + 3] == 255, "P2=0: unset pixels take register 0");
        Term v;
        feed(v.m, "\x1bP0;1q\"1;1;4;12#1;2;100;0;0#1~~~~\x1b\\");
        img = v.g().placements().empty() ? nullptr : v.g().image_by_key(v.g().placements()[0].image);
        expect(img && img->rgba[o + 3] == 0, "P2=1: unset pixels stay clear");
        Term a;
        feed(a.m, "\x1bPq\"2;1;2;6#1;2;100;0;0#1~~\x1b\\");
        img = a.g().placements().empty() ? nullptr : a.g().image_by_key(a.g().placements()[0].image);
        expect(img && img->height == 12, "a 2:1 pixel aspect doubles the rows");
        Term s;
        feed(s.m, "\x1b[3;5H\x1b[?80h\x1bPq#1~~\x1b\\");
        expect(s.g().placements().size() == 1 && s.g().placements()[0].row == 0 && s.g().placements()[0].col == 0 &&
                   s.row() == 2 && s.col() == 4, "DECSDM: at the top-left, the cursor stays");
        expect_str(feed(s.m, "\x1b[?80$p"), "\x1b[?80;1$y", "DECRQM 80");
        Term c;
        feed(c.m, "\x1b[2;3H\x1b[?8452h\x1bPq#1~~~~~~~~~~-~~~~~~~~~~-~~~~~~~~~~\x1b\\");
        expect(c.row() == 2 && c.col() == 4, "mode 8452: the cursor to the picture's right");
        expect_str(feed(c.m, "\x1b[?1;1;0S"), "\x1b[?1;0;1024S", "XTSMGRAPHICS: colour registers");
        expect_str(feed(c.m, "\x1b[?1;3;256S"), "\x1b[?1;0;256S", "XTSMGRAPHICS: set them");
        expect_str(feed(c.m, "\x1b[?2;1;0S"), "\x1b[?2;0;160;96S", "XTSMGRAPHICS: sixel geometry");
        expect_str(feed(c.m, "\x1b[?3;1;0S"), "\x1b[?3;1;0S", "XTSMGRAPHICS: no ReGIS");
        expect_str(feed(c.m, "\x1b[?1070$p"), "\x1b[?1070;1$y", "private colour registers by default");
        // shared registers (1070 reset): a colour set in one image holds in the next
        feed(c.m, "\x1b[?1070l\x1bPq#5;2;0;100;0#5~\x1b\\\x1bPq#5~\x1b\\");
        const auto &pls = c.g().placements();
        img = pls.empty() ? nullptr : c.g().image_by_key(pls.back().image);
        expect(img && img->rgba[1] == 255, "shared registers carry over");
    }

    // ── iTerm2 inline images ──
    {
        term::set_image_decoder([](const std::uint8_t *, std::size_t, int &w, int &h, std::vector<std::uint8_t> &px) {
            w = 4;
            h = 2;
            px.assign(4 * 2 * 4, 0x80);
            return true;
        });
        Term t;
        feed(t.m, "\x1b]1337;File=name=eA==;inline=1;width=2:" + b64("png") + "\a");
        auto d = t.draws();
        expect(d.size() == 1 && d[0].width == 16 && d[0].height == 8, "width in cells, the height by the aspect");
        expect(t.col() == 2 && t.row() == 0, "the cursor past it");
        feed(t.m, "\x1b]1337;File=inline=0:" + b64("png") + "\a");
        expect(t.draws().size() == 1, "inline=0 is a download: not shown");
        feed(t.m, "\x1b]1337;File=inline=1;width=40px;height=40px;preserveAspectRatio=0;doNotMoveCursor=1:" + b64("x") + "\a");
        d = t.draws();
        expect(d.size() == 2 && d[1].width == 40 && d[1].height == 40 && t.col() == 2, "px sizes, stretched, cursor kept");
        feed(t.m, "\x1b]1337;MultipartFile=inline=1;height=1\a\x1b]1337;FilePart=" + b64("ab") + "\a\x1b]1337;FileEnd\a");
        d = t.draws();
        expect(d.size() == 3 && d[2].height == 16 && d[2].width == 32, "the multipart form");
        term::set_image_decoder({});
        // every frame: an animated GIF plays
        term::set_frames_decoder([](const std::uint8_t *, std::size_t, int &w, int &h, std::vector<std::vector<std::uint8_t>> &f,
                                    std::vector<int> &d) {
            w = h = 1;
            f = {{255, 0, 0, 255}, {0, 255, 0, 255}};
            d = {70, 30};
            return true;
        });
        Term u;
        feed(u.m, "\x1b]1337;File=inline=1:" + b64("gif") + "\x1b\\");
        const auto &pl = u.g().placements();
        const auto *img = pl.empty() ? nullptr : u.g().image_by_key(pl[0].image);
        expect(img && img->frames.size() == 2 && img->frames[0].gap_ms == 70 && u.g().has_animations(),
               "an animated image plays");
        term::set_frames_decoder({});
    }

    std::printf(failures ? "graphics: %d FAILURES\n" : "graphics: PASS\n", failures);
    return failures ? 1 : 0;
}
