// Unit test for pure C++17 container-wl-proxy.hpp Wayland wire rewriting.
#include "../container-wl-proxy.hpp"
#include <cassert>
#include <cstring>
#include <iostream>

static std::vector<uint8_t> make_global_event(uint32_t reg_id, uint32_t gname,
                                              const std::string &iface, uint32_t ver) {
  using namespace saildroid::wlproxy::detail;
  uint32_t slen = static_cast<uint32_t>(iface.size() + 1);
  uint32_t pad = (slen + 3u) & ~3u;
  uint32_t gsz = 16u + pad + 4u;
  std::vector<uint8_t> ev(gsz, 0);
  wr_u32(ev.data(), reg_id);
  wr_u32(ev.data() + 4, (gsz << 16) | 0u);
  wr_u32(ev.data() + 8, gname);
  wr_u32(ev.data() + 12, slen);
  std::memcpy(ev.data() + 16, iface.c_str(), slen);
  wr_u32(ev.data() + 16 + pad, ver);
  return ev;
}

static std::vector<uint8_t> make_bind_req(uint32_t reg_id, uint32_t gname, const std::string &iface,
                                          uint32_t ver, uint32_t new_id) {
  using namespace saildroid::wlproxy::detail;
  uint32_t slen = static_cast<uint32_t>(iface.size() + 1);
  uint32_t pad = (slen + 3u) & ~3u;
  uint32_t bsz = 16u + pad + 8u;
  std::vector<uint8_t> req(bsz, 0);
  wr_u32(req.data(), reg_id);
  wr_u32(req.data() + 4, (bsz << 16) | 0u);
  wr_u32(req.data() + 8, gname);
  wr_u32(req.data() + 12, slen);
  std::memcpy(req.data() + 16, iface.c_str(), slen);
  wr_u32(req.data() + 16 + pad, ver);
  wr_u32(req.data() + 16 + pad + 4, new_id);
  return req;
}

int main() {
  using namespace saildroid::wlproxy;
  using namespace saildroid::wlproxy::detail;

  // --- Case 1: xdg_wm_base path ---
  {
    WireState st;
    st.resolve_app_id = [](const std::string &pkg) -> std::string {
      if (pkg == "org.example.demo") return "org.saildroid.app.pdeadbeef";
      return "";
    };

    std::vector<uint8_t> c2s(12, 0), out;
    wr_u32(c2s.data(), 1);
    wr_u32(c2s.data() + 4, (12u << 16) | 1u);
    wr_u32(c2s.data() + 8, 2);
    st.process_c2s(c2s, out);
    assert(st.registry_id == 2 && out.size() == 12);

    auto s2c = make_global_event(2, 17, "xdg_wm_base", 7);
    std::vector<uint8_t> sout;
    st.process_s2c(s2c, sout);
    assert(st.xdg_wm_base_global == 17 && !sout.empty());

    c2s = make_bind_req(2, 17, "xdg_wm_base", 1, 10);
    out.clear();
    st.process_c2s(c2s, out);
    assert(st.xdg_wm_base_id == 10);

    // get_xdg_surface(20, 5) + get_toplevel(21) -> automatically appends set_fullscreen(0)
    c2s.assign(16 + 12, 0);
    out.clear();
    wr_u32(c2s.data(), 10);
    wr_u32(c2s.data() + 4, (16u << 16) | 2u);
    wr_u32(c2s.data() + 8, 20);
    wr_u32(c2s.data() + 12, 5);
    wr_u32(c2s.data() + 16, 20);
    wr_u32(c2s.data() + 20, (12u << 16) | 1u);
    wr_u32(c2s.data() + 24, 21);
    st.process_c2s(c2s, out);
    assert(st.xdg_surfaces.count(20) == 1 && st.xdg_toplevels.count(21) == 1);
    assert(out.size() == 16 + 12 + 12);
    assert(rd_u32(out.data() + 28) == 21);
    assert(rd_u32(out.data() + 32) == ((12u << 16) | 11u));

    // set_app_id + set_maximized + unset_maximized
    c2s = build_wl_string_msg(21, 3, "waydroid.org.example.demo");
    size_t moff = c2s.size();
    c2s.resize(moff + 16, 0);
    wr_u32(c2s.data() + moff, 21);
    wr_u32(c2s.data() + moff + 4, (8u << 16) | 9u);   // set_maximized
    wr_u32(c2s.data() + moff + 8, 21);
    wr_u32(c2s.data() + moff + 12, (8u << 16) | 10u); // unset_maximized (suppressed)
    out.clear();
    st.process_c2s(c2s, out);

    uint32_t out_sz = rd_u32(out.data() + 4) >> 16;
    uint32_t out_slen = rd_u32(out.data() + 8);
    std::string mapped(reinterpret_cast<const char *>(out.data() + 12), out_slen - 1);
    assert(mapped == "org.saildroid.app.pdeadbeef");
    assert(out.size() == out_sz + 12);
    assert(rd_u32(out.data() + out_sz + 4) == ((12u << 16) | 11u));

    // wl_display.delete_id(21) cleans up tracking
    s2c.assign(12, 0);
    wr_u32(s2c.data(), 1);
    wr_u32(s2c.data() + 4, (12u << 16) | 1u);
    wr_u32(s2c.data() + 8, 21);
    sout.clear();
    st.process_s2c(s2c, sout);
    assert(st.xdg_toplevels.count(21) == 0);
  }

  // --- Case 2: Lipstick wl_shell mode (suppresses xdg_wm_base when qt_surface_extension + wl_shell exist) ---
  {
    WireState st;
    st.prefer_wl_shell = true;
    st.resolve_app_id = [](const std::string &pkg) -> std::string {
      if (pkg == "org.example.demo") return "org.saildroid.app.p12345678";
      return "";
    };
    st.registry_id = 2;

    std::vector<uint8_t> s2c, sout;
    auto g1 = make_global_event(2, 7, "qt_surface_extension", 1);
    auto g2 = make_global_event(2, 14, "wl_shell", 1);
    auto g3 = make_global_event(2, 18, "xdg_wm_base", 7);
    s2c.insert(s2c.end(), g1.begin(), g1.end());
    s2c.insert(s2c.end(), g2.begin(), g2.end());
    s2c.insert(s2c.end(), g3.begin(), g3.end());
    st.process_s2c(s2c, sout);
    assert(st.seen_qt_surface_ext && st.wl_shell_global == 14);
    // xdg_wm_base global was filtered out so Lipstick wl_shell is chosen cleanly
    assert(sout.size() == g1.size() + g2.size());

    auto c2s = make_bind_req(2, 14, "wl_shell", 1, 30);
    std::vector<uint8_t> out;
    st.process_c2s(c2s, out);
    assert(st.wl_shell_id == 30);

    // get_shell_surface(31, surf=5) + set_class("waydroid.org.example.demo") + set_toplevel()
    c2s.assign(16, 0);
    wr_u32(c2s.data(), 30);
    wr_u32(c2s.data() + 4, (16u << 16) | 0u);
    wr_u32(c2s.data() + 8, 31);
    wr_u32(c2s.data() + 12, 5);
    auto sc = build_wl_string_msg(31, 9, "waydroid.org.example.demo");
    c2s.insert(c2s.end(), sc.begin(), sc.end());
    size_t toff = c2s.size();
    c2s.resize(toff + 8, 0);
    wr_u32(c2s.data() + toff, 31);
    wr_u32(c2s.data() + toff + 4, (8u << 16) | 3u);  // set_toplevel
    out.clear();
    st.process_c2s(c2s, out);
    assert(st.wl_shell_surfaces.count(31) == 1);
    // Expected: get_shell_surface(16) + rewritten set_class + set_toplevel(8) + set_fullscreen(20)
    uint32_t cls_sz = rd_u32(out.data() + 16 + 4) >> 16;
    uint32_t cls_slen = rd_u32(out.data() + 16 + 8);
    std::string mapped(reinterpret_cast<const char *>(out.data() + 16 + 12), cls_slen - 1);
    assert(mapped == "org.saildroid.app.p12345678");
    assert(out.size() == 16 + cls_sz + 8 + 20);
    assert(rd_u32(out.data() + 16 + cls_sz + 8) == 31);
    assert(rd_u32(out.data() + 16 + cls_sz + 12) == ((20u << 16) | 5u));

    // Also test proactive set_class injection when HWC calls set_toplevel without set_class
    st.resolve_app_id = [](const std::string &) -> std::string {
      return "org.saildroid.app.pinjected";
    };
    c2s.assign(16 + 8, 0);
    wr_u32(c2s.data(), 30);
    wr_u32(c2s.data() + 4, (16u << 16) | 0u);  // get_shell_surface(32, 6)
    wr_u32(c2s.data() + 8, 32);
    wr_u32(c2s.data() + 12, 6);
    wr_u32(c2s.data() + 16, 32);
    wr_u32(c2s.data() + 20, (8u << 16) | 3u);  // set_toplevel without prior set_class
    out.clear();
    st.process_c2s(c2s, out);
    // Expected: get_shell_surface(16) + injected set_class + set_toplevel(8) + set_fullscreen(20)
    uint32_t inj_sz = rd_u32(out.data() + 16 + 4) >> 16;
    assert((rd_u32(out.data() + 16 + 4) & 0xffffu) == 9u);
    uint32_t inj_slen = rd_u32(out.data() + 16 + 8);
    std::string inj_cls(reinterpret_cast<const char *>(out.data() + 16 + 12), inj_slen - 1);
    assert(inj_cls == "org.saildroid.app.pinjected");
    assert(out.size() == 16 + inj_sz + 8 + 20);
  }

  std::cout << "CONTAINER_WL_PROXY=PASS|xdg_rewrite=ok|wl_shell_lipstick=ok|delete_id=ok\n";
  return 0;
}
