// SPDX-License-Identifier: MIT
//
// Getting the pixels: base64, the transmission media (direct, file, temp
// file, shared memory), zlib, the formats (palette indexed 8/16, RGB, RGBA,
// PNG), and recolouring indexed images when the theme changes.

#include "graphics_internal.hpp"

#include "toe/core/target.hpp"
#include "toe/term/palette.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>

#if TOE_OS_POSIX
#include <climits>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#define TOE_GFX_MEDIA 1
#endif

namespace toe::term {

namespace {
PngDecoder &png_slot() {
    static PngDecoder d{};
    return d;
}
PngDecoder &any_slot() {
    static PngDecoder d{};
    return d;
}
FramesDecoder &frames_slot() {
    static FramesDecoder d{};
    return d;
}
ZlibInflater &zlib_slot() {
    static ZlibInflater z{};
    return z;
}
bool &media_slot() {
#ifdef TOE_GFX_MEDIA
    static bool on = true;
#else
    static bool on = false;
#endif
    return on;
}
} // namespace

void set_png_decoder(PngDecoder d) { png_slot() = std::move(d); }
void set_image_decoder(PngDecoder d) { any_slot() = std::move(d); }
void set_frames_decoder(FramesDecoder d) { frames_slot() = std::move(d); }
void set_zlib_inflater(ZlibInflater z) { zlib_slot() = std::move(z); }
void set_graphics_media_allowed(bool on) {
#ifdef TOE_GFX_MEDIA
    media_slot() = on;
#else
    (void)on;
#endif
}

namespace gfx {

const PngDecoder &png_decoder() { return png_slot(); }
const PngDecoder &image_decoder() { return any_slot() ? any_slot() : png_slot(); }
const FramesDecoder &frames_decoder() { return frames_slot(); }
const ZlibInflater &zlib_inflater() { return zlib_slot(); }
bool media_allowed() { return media_slot(); }

void b64_feed(std::string_view in, std::vector<std::uint8_t> &out, std::uint32_t &buf, int &bits) {
    static const auto table = [] {
        std::array<std::int8_t, 256> t{};
        t.fill(-1);
        const char *a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) t[static_cast<std::uint8_t>(a[i])] = static_cast<std::int8_t>(i);
        t['-'] = 62;   // the URL-safe alphabet too
        t['_'] = 63;
        return t;
    }();
    // geometric growth: an exact reserve per chunk copied the whole upload
    // again for every 4 KB chunk (kitty's icat size) -- quadratic, ~130 ms
    // for a 4 MB picture
    if (const std::size_t need = out.size() + in.size() * 3 / 4 + 3; need > out.capacity()) out.reserve(std::max(need, out.capacity() * 2));
    for (char ch : in) {
        const std::int8_t v = table[static_cast<std::uint8_t>(ch)];
        if (v < 0) {
            if (ch == '=') bits = 0;   // padding ends a quantum
            continue;
        }
        buf = (buf << 6) | static_cast<std::uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>((buf >> bits) & 0xFF));
        }
    }
}

std::vector<std::uint8_t> b64_decode(std::string_view in) {
    std::vector<std::uint8_t> out;
    std::uint32_t buf = 0;
    int bits = 0;
    b64_feed(in, out, buf, bits);
    return out;
}

const std::array<Rgb, 256> &default_colors() {
    static const std::array<Rgb, 256> c = [] {
        const Palette p;
        std::array<Rgb, 256> t{};
        for (int i = 0; i < 248; ++i) t[static_cast<std::size_t>(i)] = p.by_index(static_cast<std::uint8_t>(i));
        const Rgb fg = p.default_fg(), bg = p.default_bg();
        t[248] = bg;
        t[249] = fg;
        t[250] = fg;   // selection bg, taken from the cell: the fg
        t[251] = bg;
        t[252] = p.cursor_color();
        t[253] = bg;
        t[254] = fg;
        t[255] = fg;
        return t;
    }();
    return c;
}

void blit(std::vector<std::uint8_t> &canvas, int cw, const std::uint8_t *src, int w, int h, int src_stride, int x, int y,
          bool overwrite) {
    for (int r = 0; r < h; ++r) {
        std::uint8_t *d = canvas.data() + (static_cast<std::size_t>(y + r) * static_cast<std::size_t>(cw) + static_cast<std::size_t>(x)) * 4;
        const std::uint8_t *s = src + static_cast<std::size_t>(r) * static_cast<std::size_t>(src_stride);
        if (overwrite) {
            std::memcpy(d, s, static_cast<std::size_t>(w) * 4);
            continue;
        }
        for (int i = 0; i < w; ++i, d += 4, s += 4) {
            const unsigned sa = s[3];
            if (sa == 255) { std::memcpy(d, s, 4); continue; }
            if (sa == 0) continue;
            const unsigned da = d[3];
            // straight alpha, source over: a = sa + da(1 - sa)
            const unsigned oa = sa * 255 + da * (255 - sa);   // x255
            if (oa == 0) { std::memset(d, 0, 4); continue; }
            for (int k = 0; k < 3; ++k)
                d[k] = static_cast<std::uint8_t>((s[k] * sa * 255 + d[k] * da * (255 - sa) + oa / 2) / oa);
            d[3] = static_cast<std::uint8_t>((oa + 127) / 255);
        }
    }
}

bool read_media(char medium, const std::string &name, std::size_t size, std::size_t offset, std::size_t cap,
                std::vector<std::uint8_t> &out) {
#ifdef TOE_GFX_MEDIA
    if (name.empty() || name.find('\0') != std::string::npos) return false;
    const auto read_fd = [&](int fd) -> bool {
        struct stat st {};
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return false;
        const auto total = static_cast<std::size_t>(st.st_size);
        if (offset > total) return false;
        const std::size_t avail = total - offset;
        const std::size_t want = size == 0 ? avail : size;
        if (want > avail || want > cap) return false;
        out.resize(want);
        std::size_t got = 0;
        while (got < want) {
            const ssize_t n = pread(fd, out.data() + got, want - got, static_cast<off_t>(offset + got));
            if (n <= 0) return false;
            got += static_cast<std::size_t>(n);
        }
        return true;
    };
    if (medium == 's') {
        const int fd = shm_open(name.c_str(), O_RDONLY, 0);
        if (fd < 0) return false;
        const bool ok = read_fd(fd);
        shm_unlink(name.c_str());   // the terminal owns it now: read, unlink, close
        close(fd);
        return ok;
    }
    // A file: follow the links (a loop fails), refuse the kernel's and the
    // devices' trees and anything not a regular file -- all BEFORE opening,
    // since opening can itself do things.
    char resolved[PATH_MAX];
    if (realpath(name.c_str(), resolved) == nullptr) return false;
    const std::string path = resolved;
    const auto under = [&](std::string_view dir) {
        return path.size() > dir.size() && path.compare(0, dir.size(), dir) == 0 && path[dir.size()] == '/';
    };
    if ((under("/proc") || under("/sys") || under("/dev")) && !under("/dev/shm")) return false;
    struct stat st {};
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return false;
    const bool ok = read_fd(fd);
    close(fd);
    if (medium == 't' && path.find("tty-graphics-protocol") != std::string::npos) {
        // delete it only from a temp directory
        std::vector<std::string> dirs = {"/tmp", "/dev/shm", "/var/tmp"};
        if (const char *t = std::getenv("TMPDIR"); t != nullptr && *t != 0) dirs.emplace_back(t);
        for (auto &d : dirs) {
            char rd[PATH_MAX];
            if (realpath(d.c_str(), rd) == nullptr) continue;
            std::string dir = rd;
            while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
            if (under(dir)) {
                unlink(path.c_str());
                break;
            }
        }
    }
    return ok;
#else
    (void)medium; (void)name; (void)size; (void)offset; (void)cap; (void)out;
    return false;
#endif
}

} // namespace gfx

std::string Graphics::load(const Cmd &c, std::vector<std::uint8_t> &&data, int &w, int &h, std::vector<std::uint8_t> &rgba,
                           std::vector<std::uint8_t> *indices) const {
    std::vector<std::uint8_t> raw;
    const char medium = c.ch('t', 'd');
    if (medium == 'd') {
        raw = std::move(data);
    } else if (medium == 'f' || medium == 't' || medium == 's') {
        // every failure, whatever it was, reads the same to the client
        if (!gfx::media_allowed()) return "EBADF:Failed to read image file";
        const std::string name(data.begin(), data.end());
        const auto size = static_cast<std::size_t>(std::max<std::int64_t>(c.get('S'), 0));
        const auto off = static_cast<std::size_t>(std::max<std::int64_t>(c.get('O'), 0));
        if (!gfx::read_media(medium, name, size, off, quota_, raw)) return "EBADF:Failed to read image file";
    } else {
        return "EINVAL:Unknown transmission medium";
    }
    if (c.ch('o', 0) == 'z') {
        const ZlibInflater &z = gfx::zlib_inflater();
        std::vector<std::uint8_t> out;
        if (!z) return "EINVAL:Compression is not supported";
        if (!z(raw.data(), raw.size(), out)) return "EINVAL:Failed to inflate the image data";
        raw = std::move(out);
    } else if (c.given('o')) {
        return "EINVAL:Unknown compression";
    }
    const int f = c.i32('f', 32);
    if (f == 100) {
        const PngDecoder &dec = gfx::png_decoder();
        if (!dec) return "EINVAL:PNG is not supported";
        if (!dec(raw.data(), raw.size(), w, h, rgba) || w <= 0 || h <= 0 ||
            rgba.size() != static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4)
            return "EBADPNG:Failed to decode the PNG data";
        if (w > gfx::kMaxSide || h > gfx::kMaxSide) return "EFBIG:Image too large";
        return {};
    }
    const int bpp = f == 8 ? 1 : f == 16 ? 2 : f == 24 ? 3 : f == 32 ? 4 : 0;
    if (bpp == 0) return "EINVAL:Unknown image format";
    if ((bpp <= 2) && indices == nullptr) return "EINVAL:Indexed formats are not supported here";
    w = c.i32('s');
    h = c.i32('v');
    if (w <= 0 || h <= 0) return "EINVAL:Zero width or height";
    if (w > gfx::kMaxSide || h > gfx::kMaxSide) return "EFBIG:Image too large";
    const std::size_t px = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    const std::size_t need = px * static_cast<std::size_t>(bpp);
    if (raw.size() < need)
        return "ENODATA:Insufficient image data: " + std::to_string(raw.size()) + " < " + std::to_string(need);
    if (bpp <= 2) {
        indices->assign(raw.begin(), raw.begin() + static_cast<std::ptrdiff_t>(need));
        rgba.assign(px * 4, 0);   // painted by repaint_indexed
        return {};
    }
    if (bpp == 4) {
        raw.resize(need);
        rgba = std::move(raw);
        return {};
    }
    rgba.resize(px * 4);
    for (std::size_t i = 0, o = 0; i < need; i += 3, o += 4) {
        rgba[o] = raw[i];
        rgba[o + 1] = raw[i + 1];
        rgba[o + 2] = raw[i + 2];
        rgba[o + 3] = 0xFF;
    }
    return {};
}

void Graphics::repaint_indexed(Image &img) const {
    if (img.indexed == 0) return;
    const auto &pal = colors_set_ ? colors_ : gfx::default_colors();
    const std::size_t px = static_cast<std::size_t>(img.width) * static_cast<std::size_t>(img.height);
    const std::size_t step = img.indexed == 16 ? 2 : 1;
    if (img.indices.size() < px * step) return;
    img.rgba.resize(px * 4);
    for (std::size_t i = 0; i < px; ++i) {
        const Rgb c = pal[img.indices[i * step]];
        img.rgba[i * 4] = c.r;
        img.rgba[i * 4 + 1] = c.g;
        img.rgba[i * 4 + 2] = c.b;
        img.rgba[i * 4 + 3] = step == 2 ? img.indices[i * 2 + 1] : 0xFF;
    }
}

bool Graphics::set_colors(const std::array<Rgb, 256> &colors) {
    if (colors_set_ && colors == colors_) return false;
    colors_ = colors;
    colors_set_ = true;
    bool any = false;
    for (auto &[k, img] : images_) {
        if (img.indexed == 0) continue;
        repaint_indexed(img);
        img.version = ++pixels_seq_;
        any = true;
    }
    if (any) ++revision_;
    return any;
}

} // namespace toe::term
