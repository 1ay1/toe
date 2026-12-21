// SPDX-License-Identifier: MIT
//
// Inline pictures: the kitty graphics protocol (APC _G), sixel (DCS q) and
// iTerm2's inline images (OSC 1337 File=). This owns the decoded pixels and
// the placements that pin them onto the cell grid; the Screen feeds it the
// escape codes and tells it when text scrolls, and the host asks the Screen
// for `picture_draws()` -- where each picture lands this frame.
//
// The kitty protocol is implemented in full
// (https://sw.kovidgoyal.net/kitty/graphics-protocol/):
//   actions   t T q p d f a c, feature queries (e=)
//   formats   f=8/16 (palette indexed, recoloured with the theme), 24, 32,
//             100 (PNG, through the host's decoder); o=z (host's inflater)
//   media     t=d direct (chunked, m=1), t=f file, t=t temp file, t=s shared
//             memory, with S= size and O= offset
//   ids       i= image ids, I= image numbers (the terminal picks the id),
//             p= placement ids, replies (OK / ENOENT / EINVAL / ...), q=1/2
//   display   x y w h source rect, X Y cell offsets, c r span (aspect kept),
//             z (under the text, under cell backgrounds), C=1, U=1 virtual
//             placements shown through U+10EEEE placeholder cells, relative
//             placements P Q H V (chains, ECYCLE, ETOODEEP, ENOPARENT)
//   delete    d= a i n c f p q r x y z, each lower (placements) and upper
//             (and the image data) case
//   animation a=f frames (partial rects, base frame c=, edit r=, X=1
//             overwrite, Y= background, z= gap, gapless frames), a=a
//             control (s= stop / loading / run, v= loops, c= current frame,
//             r=+z= gaps), a=c composition
//   storage   a quota per screen; the oldest unplaced images go first
// Placements live in rows relative to the screen's first live row (negative:
// scrolled into the history), so they scroll with the text, inside margins
// too (clipped at them), and survive a full history.

#ifndef TOE_TERM_GRAPHICS_HPP
#define TOE_TERM_GRAPHICS_HPP

#include "toe/core/types.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace toe::term {

// A PNG decoder, supplied by the host. toe links no image codec — decoding
// compressed images is not terminal work, and a host that renders pictures
// already has a decoder. Install one to accept kitty `f=100` (PNG)
// transmissions; raw RGB/RGBA (f=24/32) always work without it.
//
// Contract: decode `len` bytes at `data` into tightly-packed RGBA8, top-left
// origin; set w/h; return false on any malformed input (never throw).
using PngDecoder = std::function<bool(const std::uint8_t *data, std::size_t len, int &w, int &h,
                                      std::vector<std::uint8_t> &rgba)>;

// Install (or clear, with {}) the process-wide PNG decoder.
void set_png_decoder(PngDecoder d);

// Any-format decoder for iTerm2 inline images (OSC 1337 File=), which send
// the file as is (PNG, JPEG, GIF...). Same contract as PngDecoder. Without
// one, the PNG decoder is tried.
void set_image_decoder(PngDecoder d);

// The same, every frame: an animated GIF plays (each frame straight RGBA8,
// w*h*4, with its display time in ms). Tried before the one-frame decoders.
using FramesDecoder = std::function<bool(const std::uint8_t *data, std::size_t len, int &w, int &h,
                                         std::vector<std::vector<std::uint8_t>> &frames, std::vector<int> &delays_ms)>;
void set_frames_decoder(FramesDecoder d);

// A zlib (RFC 1950) inflater, supplied by the host, for kitty's o=z
// payloads (compressed RGB/RGBA, as kitty's icat sends them). Contract:
// inflate `len` bytes at `data` into `out`; false on malformed input.
using ZlibInflater = std::function<bool(const std::uint8_t *data, std::size_t len, std::vector<std::uint8_t> &out)>;
void set_zlib_inflater(ZlibInflater z);

// Whether t=f / t=t / t=s (reading the pixels from a file or shared memory
// the client names) is allowed. On by default where the platform has them.
void set_graphics_media_allowed(bool on);

// One decoded image: tightly-packed RGBA8, top-left origin.
struct Image {
    std::uint64_t key{0};                // unique for the life of the screen: what a host keys its texture on
    std::uint32_t id{0};                 // the client's id (i=, or picked for I=); 0: anonymous
    std::uint32_t number{0};             // I=
    int width{0}, height{0};             // pixels
    std::vector<std::uint8_t> rgba;      // width*height*4: the frame shown now
    // Animation (a=f): every frame's pixels, frames[0] the root. Empty for
    // a still image (rgba is its only frame).
    struct Frame {
        std::vector<std::uint8_t> rgba;
        int gap_ms{40};                  // 0: gapless (never shown, skipped over)
    };
    std::vector<Frame> frames;
    int root_gap_ms{0};                  // the root frame's gap while `frames` is empty
    int current{0};                      // 0-based frame shown now
    enum class Anim : std::uint8_t { stopped, loading, running };
    Anim anim{Anim::stopped};
    int max_loops{0};                    // 0 forever, else how many times to play
    int loops_done{0};
    std::uint64_t next_advance_ms{0};    // wall-clock deadline for the next frame (0: unseeded)
    // f=8 / f=16: palette indices (and alpha), recoloured when the theme changes
    std::uint8_t indexed{0};
    std::vector<std::uint8_t> indices;
    bool transient{false};               // N=1
    std::uint64_t created{0};            // creation order (newest with a number; eviction)
    // Bumped whenever `rgba` (what is shown) changes -- a retransmission, an
    // animation frame: a host keys its texture on (key, version).
    std::uint64_t version{0};

    [[nodiscard]] int frame_count() const noexcept { return frames.empty() ? 1 : static_cast<int>(frames.size()); }
    [[nodiscard]] std::size_t bytes() const noexcept;
};

// One placement of an image.
struct Placement {
    std::uint64_t key{0};                // unique (children name their parent by it)
    std::uint64_t image{0};              // Image::key
    std::uint32_t image_id{0};           // the client's id for it (0: anonymous)
    std::uint32_t placement_id{0};       // p=
    std::int32_t row{0};                 // top row, relative to the first live row (< 0: in the history)
    std::int32_t col{0};                 // left column
    int cols{0}, rows{0};                // c=, r= (0: derived)
    int x_off{0}, y_off{0};              // X=, Y=: px into the first cell
    int dst_w{0}, dst_h{0};              // set: drawn exactly this size (px) -- a picture clipped by a margin
    std::int32_t z{0};                   // z-index (draw order)
    // Source crop within the image (x,y,w,h in px; w/h 0 = to the edge).
    int src_x{0}, src_y{0}, src_w{0}, src_h{0};
    bool is_virtual{false};              // U=1: shown through placeholder cells only
    std::uint64_t parent{0};             // relative placement: the parent's key (0: none)
    std::int32_t off_h{0}, off_v{0};     // H=, V=: cells from the parent's top-left
    bool sixel{false};
    bool inline_image{false};            // OSC 1337
    // A picture that kept its aspect inside c x r (iTerm2's preserveAspectRatio=0 turns it off)
    bool stretch{false};
};

// Where one picture (or one placeholder run) is drawn this frame.
struct PictureDraw {
    std::uint64_t image{0};              // Image::key
    std::int32_t row{0}, col{0};         // viewport cell the offsets count from (row may be < 0)
    int x{0}, y{0};                      // device px from that cell's top-left
    int width{0}, height{0};             // device px
    float src_x{0}, src_y{0}, src_w{0}, src_h{0};   // the part of the image shown (image px)
    std::int32_t z{0};
    // kitty: z < 0 is under the text; z < INT32_MIN/2 under cell backgrounds too
    enum class Layer : std::uint8_t { under_backgrounds, under_text, over_text };
    Layer layer{Layer::over_text};
};

// What the screen tells the graphics about itself for one command.
struct GfxContext {
    std::int32_t cursor_row{0}, cursor_col{0};   // live screen cell
    std::int32_t rows{0}, cols{0};               // screen size
    int cell_w{0}, cell_h{0};                    // device px
};

// The graphics state for one screen (primary or alt).
class Graphics {
public:
    // Handle one kitty graphics APC payload (the bytes between ESC _ and ST,
    // starting at 'G'). `reply` receives the response the client expects,
    // if any. Returns true if anything visible changed.
    bool handle_apc(std::string_view data, const GfxContext &ctx, std::string *reply = nullptr);

    // Decode a sixel image (the DCS payload after the 'q') and place it at the
    // cursor (or at the top-left, `at_origin`: DECSDM). `params` are the DCS
    // parameters before 'q'. Returns true on success.
    bool handle_sixel(std::string_view params, std::string_view data, const GfxContext &ctx, bool at_origin = false);
    // Sixel colour registers: private per image (mode 1070, the default) or
    // shared between images; how many there are (XTSMGRAPHICS).
    void set_sixel_private_colors(bool on) noexcept { sixel_private_ = on; }
    [[nodiscard]] bool sixel_private_colors() const noexcept { return sixel_private_; }
    [[nodiscard]] int sixel_registers() const noexcept { return sixel_registers_; }
    void set_sixel_registers(int n) noexcept;

    // iTerm2 inline image (OSC 1337 ; File=<args>:<base64>): `body` is what
    // follows "File=". Returns true if a picture was placed.
    bool handle_iterm_file(std::string_view body, const GfxContext &ctx);
    // iTerm2's multipart form: MultipartFile=<args>, FilePart=<b64>, FileEnd.
    bool handle_iterm_part(std::string_view key, std::string_view value, const GfxContext &ctx);

    [[nodiscard]] const std::vector<Placement> &placements() const noexcept { return placements_; }
    // An image by the client's id (i=), or by its key.
    [[nodiscard]] const Image *image(std::uint32_t id) const noexcept;
    [[nodiscard]] const Image *image_by_key(std::uint64_t key) const noexcept {
        auto it = images_.find(key);
        return it == images_.end() ? nullptr : &it->second;
    }
    [[nodiscard]] const std::unordered_map<std::uint64_t, Image> &images() const noexcept { return images_; }
    [[nodiscard]] bool empty() const noexcept { return placements_.empty(); }
    [[nodiscard]] bool has_images() const noexcept { return !images_.empty(); }
    [[nodiscard]] bool has_virtual() const noexcept { return virtual_count_ > 0; }
    [[nodiscard]] std::size_t bytes_used() const noexcept { return used_; }
    [[nodiscard]] std::size_t quota() const noexcept { return quota_; }
    void set_quota(std::size_t bytes) noexcept { quota_ = bytes; }

    // A monotonically increasing token bumped whenever images/placements change.
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }

    // Drop everything (RIS).
    void clear();
    // ED 2: every placement on the screen (not the history, not virtual ones).
    bool clear_screen(int cell_w, int cell_h);
    // ED 3: what lives wholly in the history.
    bool clear_history(int cell_w, int cell_h);
    // The text scrolled by `amount` rows (< 0 up) between rows [top, bottom].
    // `margins`: a region smaller than the screen (pictures outside it stay,
    // those inside are clipped at its edges); otherwise everything moves and
    // what goes above `limit` (-history size) is dropped.
    void scroll(std::int32_t amount, std::int32_t top, std::int32_t bottom, bool margins, std::int32_t limit,
                int cell_w, int cell_h);
    // A reflow moved the lines: where each row went (nullopt: gone).
    void remap_rows(const std::function<std::optional<std::int32_t>(std::int32_t)> &where);

    // The colours f=8/16 pixels take: 0-247 the palette, 248 default bg,
    // 249 default fg, 250/251 selection bg/fg, 252 cursor, 253 cursor text,
    // 254 URL, 255 reserved (fg). Returns true when indexed images repainted.
    bool set_colors(const std::array<Rgb, 256> &colors);

    // Advance animated images to wall-clock now_ms. True if a frame changed.
    bool advance_animations(std::uint64_t now_ms);
    // The soonest wall-clock ms any animation needs a frame flip, or 0 if none
    // are running — the host uses it to schedule its next wake.
    [[nodiscard]] std::uint64_t next_animation_deadline() const noexcept;
    [[nodiscard]] bool has_animations() const noexcept;

    // The display the last command made, if any: the screen moves the cursor
    // past it (kitty: right by cols, down rows-1, unless C=1; sixel: to the
    // line below it).
    struct Placed {
        int rows{1}, cols{1};
        bool move_cursor{true};
        bool sixel{false};
        bool iterm{false};
    };
    [[nodiscard]] const std::optional<Placed> &last_placed() const noexcept { return last_placed_; }

    // ── layout (for the screen's picture_draws) ──
    struct Geometry {
        int cols{1}, rows{1};            // cells covered
        int x{0}, y{0}, w{0}, h{0};      // destination, px from the anchor cell's top-left
        float sx{0}, sy{0}, sw{0}, sh{0};// source rect, image px
        bool empty{true};
    };
    [[nodiscard]] Geometry layout(const Placement &p, int cell_w, int cell_h) const;
    // The anchor of a placement (row relative to the first live row, col),
    // following relative placements up their chain. `virtual_at` answers
    // where a virtual parent is (from the placeholder cells), if anywhere.
    using VirtualAt = std::function<std::optional<std::pair<std::int32_t, std::int32_t>>(const Placement &)>;
    [[nodiscard]] std::optional<std::pair<std::int32_t, std::int32_t>> anchor(const Placement &p, const VirtualAt &virtual_at = {}) const;
    // The virtual placement a placeholder names: image id, placement id (0: any).
    [[nodiscard]] const Placement *virtual_placement(std::uint32_t image_id, std::uint32_t placement_id) const;

    // A host moving this terminal (restore.hpp): image `id`, just sent here
    // as a kitty transmission, becomes the one it was there -- anonymous
    // again if it was (`anonymous`), its I= number, transient -- and is placed
    // where it was (rows relative to the first live row). False: no such image.
    bool adopt(std::uint32_t id, bool anonymous, std::uint32_t number, bool transient, std::vector<Placement> placements);

private:
    // One parsed control block: every key's value, by its letter.
    struct Cmd {
        std::array<std::int64_t, 128> v{};
        std::array<bool, 128> has{};
        [[nodiscard]] std::int64_t get(char k, std::int64_t def = 0) const noexcept {
            const auto i = static_cast<unsigned char>(k);
            return i < 128 && has[i] ? v[i] : def;
        }
        [[nodiscard]] bool given(char k) const noexcept {
            const auto i = static_cast<unsigned char>(k);
            return i < 128 && has[i];
        }
        [[nodiscard]] char ch(char k, char def) const noexcept {
            return given(k) ? static_cast<char>(get(k)) : def;
        }
        [[nodiscard]] std::uint32_t u32(char k) const noexcept {
            return static_cast<std::uint32_t>(get(k));
        }
        [[nodiscard]] int i32(char k, int def = 0) const noexcept {
            return static_cast<int>(get(k, def));
        }
    };
    static bool parse(std::string_view control, Cmd &out);

    // A transmission in progress across m=1 chunks: the first chunk's keys
    // and the bytes so far (base64 decoded as they arrive).
    struct Loading {
        bool active{false};
        Cmd cmd{};
        std::vector<std::uint8_t> bytes;
        std::uint32_t b64_buf{0};
        int b64_bits{0};
        std::string error;               // set once a chunk failed: the rest are dropped
    };
    Loading loading_{};

    struct Outcome {                     // what a command answers
        std::string error;               // "" OK, else "ECODE:message"
        std::uint32_t id{0}, number{0}, placement{0};
        bool reply{true};
    };
    void respond(const Cmd &c, const Outcome &o, std::string *reply) const;

    void transmit(const Cmd &c, std::vector<std::uint8_t> &&data, const GfxContext &ctx, Outcome &out, bool &changed);
    void put(const Cmd &c, Image &img, const GfxContext &ctx, Outcome &out, bool &changed);
    void do_delete(const Cmd &c, const GfxContext &ctx, bool &changed);
    void frame(const Cmd &c, std::vector<std::uint8_t> &&data, Outcome &out, bool &changed);
    void animate(const Cmd &c, Outcome &out, bool &changed);
    void compose(const Cmd &c, Outcome &out, bool &changed);
    std::string feature_query(const Cmd &c) const;

    // Read the pixels a command names (direct bytes, a file, shared memory),
    // inflate and decode them. "" on success, else the error reply.
    std::string load(const Cmd &c, std::vector<std::uint8_t> &&data, int &w, int &h, std::vector<std::uint8_t> &rgba,
                     std::vector<std::uint8_t> *indices) const;

    Image *find(const Cmd &c);           // by i= or (newest) I=
    Image *find_id(std::uint32_t id);
    Image &store(Image &&img);           // takes the quota, evicting
    void erase_image(std::uint64_t key);
    // Remove placements matching `pred` (and every placement relative to
    // them); `free` also drops images left with none. Returns how many.
    std::size_t remove_placements(const std::function<bool(const Placement &)> &pred, bool free);
    void evict(std::size_t need, std::uint64_t keep);
    void account();
    void repaint_indexed(Image &img) const;
    void show_frame(Image &img, int index);
    std::uint32_t fresh_id();
    std::uint64_t place(Placement &&pl);  // insert, replacing the same (image id, placement id)

    std::unordered_map<std::uint64_t, Image> images_{};
    std::vector<Placement> placements_{};
    std::uint64_t next_key_{1};
    std::uint32_t next_id_{1u << 31};      // ids the terminal picks for I= (kitty: high, away from clients')
    std::uint64_t revision_{0};
    std::uint64_t pixels_seq_{0};          // Image::version source
    std::size_t used_{0};
    std::size_t quota_{320u << 20};        // kitty: 320 MB per buffer
    std::size_t virtual_count_{0};
    std::optional<Placed> last_placed_{};
    std::array<Rgb, 256> colors_{};
    bool colors_set_{false};

    // sixel
    bool sixel_private_{true};
    int sixel_registers_{1024};
    std::vector<std::uint32_t> sixel_shared_{};   // the shared registers (1070 reset)
    // iTerm2 multipart
    std::string iterm_args_{};
    std::string iterm_b64_{};
    bool iterm_multipart_{false};
};

} // namespace toe::term

#endif // TOE_TERM_GRAPHICS_HPP
