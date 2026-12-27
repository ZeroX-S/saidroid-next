// Unit test for pure C++17 container-cards.hpp screencap RGBA->XRGB8888 2x downsampling.
#include "../container-cards.hpp"
#include <cassert>
#include <cstring>
#include <iostream>

int main() {
  using namespace saildroid::ccards;

  // Build synthetic 128x256 RGBA_8888 Android screencap buffer (R=0x20, G=0x80, B=0xE0, A=0xFF)
  const uint32_t w = 128, h = 256, fmt = 1, cs = 1;
  std::vector<uint8_t> raw(16u + w * h * 4u, 0);
  std::memcpy(raw.data() + 0, &w, 4);
  std::memcpy(raw.data() + 4, &h, 4);
  std::memcpy(raw.data() + 8, &fmt, 4);
  std::memcpy(raw.data() + 12, &cs, 4);
  for (size_t i = 16; i < raw.size(); i += 4) {
    raw[i + 0] = 0x20;  // R
    raw[i + 1] = 0x80;  // G
    raw[i + 2] = 0xe0;  // B
    raw[i + 3] = 0xff;  // A
  }

  SnapshotRgba snap;
  assert(parse_and_downsample_screencap(raw.data(), raw.size(), snap));
  assert(snap.width == 64 && snap.height == 128 && snap.buf_scale == 2);
  assert(snap.xrgb_pixels.size() == 64u * 128u);
  assert(snap.xrgb_pixels[0] == 0xff2080e0u);
  assert(snap.xrgb_pixels.back() == 0xff2080e0u);

  // Reject truncated buffer cleanly
  SnapshotRgba bad;
  assert(!parse_and_downsample_screencap(raw.data(), 100, bad));

  // Verify Qt5/Lipstick QWindow::Visibility classification (Hidden=0, Minimized=3 -> background)
  assert(is_switcher_background_visibility(0));
  assert(is_switcher_background_visibility(3));
  assert(!is_switcher_background_visibility(1));
  assert(!is_switcher_background_visibility(2));
  assert(!is_switcher_background_visibility(4));
  assert(!is_switcher_background_visibility(5));

  std::cout
      << "CONTAINER_MULTI_CARDS=PASS|downsample_2x=ok|xrgb8888=ok|bounds_guard=ok|vis_filter=ok\n";
  return 0;
}
