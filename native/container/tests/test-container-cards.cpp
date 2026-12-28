// Unit test for pure C++17 container-cards.hpp 5:8 Sailfish OS Switcher Cover
// aspect-fit rendering (portrait, landscape, BGRA, bounds guard, visibility filter).
#include "../container-cards.hpp"
#include <cassert>
#include <cstring>
#include <iostream>

static std::vector<uint8_t> make_screencap(uint32_t w, uint32_t h, uint32_t fmt, uint8_t r,
                                           uint8_t g, uint8_t b) {
  std::vector<uint8_t> raw(16u + static_cast<size_t>(w) * h * 4u, 0);
  uint32_t cs = 1;
  std::memcpy(raw.data() + 0, &w, 4);
  std::memcpy(raw.data() + 4, &h, 4);
  std::memcpy(raw.data() + 8, &fmt, 4);
  std::memcpy(raw.data() + 12, &cs, 4);
  for (size_t i = 16; i < raw.size(); i += 4) {
    raw[i + 0] = r;
    raw[i + 1] = g;
    raw[i + 2] = b;
    raw[i + 3] = 0xff;
  }
  return raw;
}

int main() {
  using namespace saildroid::ccards;

  // 1. Standard 1080x2400 tall phone frame -> exact 5:8 cover (540x864)
  int cw = 0, ch = 0;
  cover_buffer_dimensions(1080, 2400, cw, ch);
  assert(cw == 540 && ch == 864);
  // Landscape 2400x1080 video frame -> portrait 5:8 cover (540x864)
  cover_buffer_dimensions(2400, 1080, cw, ch);
  assert(cw == 540 && ch == 864);

  // 2. Tall portrait 128x256 RGBA_8888 -> 64x102 5:8 cover with #101820 pillarboxes
  auto raw_p = make_screencap(128, 256, 1, 0x20, 0x80, 0xe0);
  SnapshotRgba snap;
  assert(parse_and_downsample_screencap(raw_p.data(), raw_p.size(), snap));
  assert(snap.width == 64 && snap.height == 102 && snap.buf_scale == 1);
  assert(snap.xrgb_pixels.size() == 64u * 102u);
  // Left & right pillarbox edges are #101820; top-center, mid-center, bottom-center are app pixels
  assert(snap.xrgb_pixels[0] == 0xff101820u);
  assert(snap.xrgb_pixels[63] == 0xff101820u);
  assert(snap.xrgb_pixels[32] == 0xff2080e0u);               // top row center (zero top crop)
  assert(snap.xrgb_pixels[51 * 64 + 32] == 0xff2080e0u);     // mid center
  assert(snap.xrgb_pixels[101 * 64 + 32] == 0xff2080e0u);    // bottom row center (zero bottom crop)

  // 3. Landscape 256x128 BGRA_8888 -> 64x102 5:8 cover with #101820 letterboxes + RB swap
  auto raw_l = make_screencap(256, 128, 5, 0xe0, 0x80, 0x20);
  SnapshotRgba snap_l;
  assert(parse_and_downsample_screencap(raw_l.data(), raw_l.size(), snap_l));
  assert(snap_l.width == 64 && snap_l.height == 102);
  assert(snap_l.xrgb_pixels[0] == 0xff101820u);              // top letterbox
  assert(snap_l.xrgb_pixels[101 * 64 + 32] == 0xff101820u);  // bottom letterbox
  assert(snap_l.xrgb_pixels[51 * 64 + 0] == 0xff2080e0u);    // left edge of full-width landscape
  assert(snap_l.xrgb_pixels[51 * 64 + 63] == 0xff2080e0u);   // right edge of full-width landscape

  // 4. Reject truncated buffer cleanly
  SnapshotRgba bad;
  assert(!parse_and_downsample_screencap(raw_p.data(), 100, bad));

  // 5. Verify Qt5/Lipstick QWindow::Visibility classification (Hidden=0, Minimized=3 -> background)
  assert(is_switcher_background_visibility(0));
  assert(is_switcher_background_visibility(3));
  assert(!is_switcher_background_visibility(1));
  assert(!is_switcher_background_visibility(2));
  assert(!is_switcher_background_visibility(4));
  assert(!is_switcher_background_visibility(5));

  std::cout << "CONTAINER_MULTI_CARDS=PASS|cover_5_8=ok|portrait_fit=ok|landscape_fit=ok|"
               "bounds_guard=ok|vis_filter=ok\n";
  return 0;
}
