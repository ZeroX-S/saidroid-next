// Unit test for pure C++17 container-wl-proxy.hpp Wayland wire rewriting,
// multi-window per-app class resolution, and Lipstick surface focus tracking.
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

    c2s = build_wl_string_msg(21, 3, "waydroid.org.example.demo");
    size_t moff = c2s.size();
    c2s.resize(moff + 16, 0);
    wr_u32(c2s.data() + moff, 21);
    wr_u32(c2s.data() + moff + 4, (8u << 16) | 9u);
    wr_u32(c2s.data() + moff + 8, 21);
    wr_u32(c2s.data() + moff + 12, (8u << 16) | 10u);
    out.clear();
    st.process_c2s(c2s, out);

    uint32_t out_sz = rd_u32(out.data() + 4) >> 16;
    uint32_t out_slen = rd_u32(out.data() + 8);
    std::string mapped(reinterpret_cast<const char *>(out.data() + 12), out_slen - 1);
    assert(mapped == "org.saildroid.app.pdeadbeef");
    assert(out.size() == out_sz + 12);

    s2c.assign(12, 0);
    wr_u32(s2c.data(), 1);
    wr_u32(s2c.data() + 4, (12u << 16) | 1u);
    wr_u32(s2c.data() + 8, 21);
    sout.clear();
    st.process_s2c(s2c, sout);
    assert(st.xdg_toplevels.count(21) == 0);
  }

  // --- Case 2: Lipstick multi-window wl_shell + per-window set_title->set_class + focus ---
  {
    WireState st;
    st.prefer_wl_shell = true;
    st.registry_id = 2;
    st.resolve_entry = [](const std::string &k) -> DesktopMatch {
      if (k == "org.example.alpha" || k == "Alpha") {
        return {"org.saildroid.app.palpha", "org.example.alpha", "Alpha"};
      }
      if (k == "org.example.beta" || k == "Beta") {
        return {"org.saildroid.app.pbeta", "org.example.beta", "Beta"};
      }
      return {};
    };
    std::vector<std::string> focused;
    st.on_surface_focus = [&](const std::string &pkg) { focused.push_back(pkg); };

    std::vector<uint8_t> s2c, sout;
    auto g1 = make_global_event(2, 7, "qt_surface_extension", 1);
    auto g2 = make_global_event(2, 14, "wl_shell", 1);
    auto g3 = make_global_event(2, 15, "wl_seat", 3);
    auto g4 = make_global_event(2, 18, "xdg_wm_base", 7);
    s2c.insert(s2c.end(), g1.begin(), g1.end());
    s2c.insert(s2c.end(), g2.begin(), g2.end());
    s2c.insert(s2c.end(), g3.begin(), g3.end());
    s2c.insert(s2c.end(), g4.begin(), g4.end());
    st.process_s2c(s2c, sout);
    assert(sout.size() == g1.size() + g2.size() + g3.size());

    auto c2s = make_bind_req(2, 14, "wl_shell", 1, 30);
    auto bseat = make_bind_req(2, 15, "wl_seat", 3, 40);
    c2s.insert(c2s.end(), bseat.begin(), bseat.end());
    // wl_seat(40).get_touch(41) (op=2)
    size_t soff = c2s.size();
    c2s.resize(soff + 12, 0);
    wr_u32(c2s.data() + soff, 40);
    wr_u32(c2s.data() + soff + 4, (12u << 16) | 2u);
    wr_u32(c2s.data() + soff + 8, 41);
    std::vector<uint8_t> out;
    st.process_c2s(c2s, out);
    assert(st.wl_shell_id == 30 && st.wl_touches.count(41) == 1);

    // Create 2 simultaneous windows (surf 5 -> Alpha, surf 6 -> Beta)
    auto add_win = [&](uint32_t ss_id, uint32_t surf_id, const std::string &title) {
      std::vector<uint8_t> m(16 + 8, 0);
      wr_u32(m.data(), 30);
      wr_u32(m.data() + 4, (16u << 16) | 0u);
      wr_u32(m.data() + 8, ss_id);
      wr_u32(m.data() + 12, surf_id);
      wr_u32(m.data() + 16, ss_id);
      wr_u32(m.data() + 20, (8u << 16) | 3u);  // set_toplevel
      auto tmsg = build_wl_string_msg(ss_id, 8, title);
      m.insert(m.end(), tmsg.begin(), tmsg.end());
      std::vector<uint8_t> o;
      st.process_c2s(m, o);
      return o;
    };
    auto out_a = add_win(31, 5, "org.example.alpha");
    auto out_b = add_win(32, 6, "org.example.beta");
    assert(st.wl_shell_class_sent[31] == "org.saildroid.app.palpha");
    assert(st.wl_shell_class_sent[32] == "org.saildroid.app.pbeta");
    assert(st.wl_surf_to_pkg[5] == "org.example.alpha");
    assert(st.wl_surf_to_pkg[6] == "org.example.beta");
    assert(!out_a.empty() && !out_b.empty());

    // Simulate Lipstick wl_touch.down on surf 5 (Alpha), then surf 6 (Beta)
    auto send_touch = [&](uint32_t surf_id) {
      std::vector<uint8_t> ev(32, 0), o;
      wr_u32(ev.data(), 41);
      wr_u32(ev.data() + 4, (32u << 16) | 0u);  // wl_touch.down
      wr_u32(ev.data() + 16, surf_id);
      st.process_s2c(ev, o);
    };
    send_touch(5);
    send_touch(5);  // duplicate ignored
    send_touch(6);
    assert(focused.size() == 2 && focused[0] == "org.example.alpha" &&
           focused[1] == "org.example.beta");
  }

  // --- Case 3: Visual freeze (attach drop + wl_buffer.release), live shell configure & unmap ---
  {
    WireState st;
    st.registry_id = 2;
    int map_cnt = 0, unmap_cnt = 0;
    st.on_live_map = [&]() { ++map_cnt; };
    st.on_live_unmap = [&]() { ++unmap_cnt; };

    // Bind wl_compositor(id=50) and wl_shell(id=51)
    auto c2s = make_bind_req(2, 1, "wl_compositor", 3, 50);
    auto bsh = make_bind_req(2, 14, "wl_shell", 1, 51);
    c2s.insert(c2s.end(), bsh.begin(), bsh.end());
    // wl_compositor.create_surface(60), wl_shell.get_shell_surface(61, 60), set_toplevel(61)
    size_t off = c2s.size();
    c2s.resize(off + 12 + 16 + 8, 0);
    wr_u32(c2s.data() + off, 50);
    wr_u32(c2s.data() + off + 4, (12u << 16) | 0u);
    wr_u32(c2s.data() + off + 8, 60);
    wr_u32(c2s.data() + off + 12, 51);
    wr_u32(c2s.data() + off + 16, (16u << 16) | 0u);
    wr_u32(c2s.data() + off + 20, 61);
    wr_u32(c2s.data() + off + 24, 60);
    wr_u32(c2s.data() + off + 28, 61);
    wr_u32(c2s.data() + off + 32, (8u << 16) | 3u);
    std::vector<uint8_t> out;
    st.process_c2s(c2s, out);
    assert(st.wl_surfaces.count(60) == 1 && st.wl_shell_surfaces.count(61) == 1 && map_cnt == 1);

    // Live 5:8 Cover configure injection + server configure override
    auto cfg = st.build_configure_for_all_shells(1080, 1728);
    assert(cfg.size() == 20 && rd_u32(cfg.data()) == 61 && (rd_u32(cfg.data() + 4) & 0xffffu) == 1u &&
           static_cast<int32_t>(rd_u32(cfg.data() + 12)) == 1080 &&
           static_cast<int32_t>(rd_u32(cfg.data() + 16)) == 1728);
    st.shell_override_w = 1080;
    st.shell_override_h = 1728;
    auto srv_cfg = build_wl_shell_configure_msg(61, 0, 1080, 2400);
    std::vector<uint8_t> sout;
    st.process_s2c(srv_cfg, sout);
    assert(sout.size() == 20 && static_cast<int32_t>(rd_u32(sout.data() + 16)) == 1728);

    // Visual freeze: attach(buf=99) dropped + wl_buffer.release(99) synthesized; commit forwarded
    st.freeze_visuals = true;
    c2s.assign(20 + 8, 0);
    wr_u32(c2s.data(), 60);
    wr_u32(c2s.data() + 4, (20u << 16) | 1u);  // attach(buf=99)
    wr_u32(c2s.data() + 8, 99);
    wr_u32(c2s.data() + 20, 60);
    wr_u32(c2s.data() + 24, (8u << 16) | 6u);  // commit
    out.clear();
    st.synth_s2c.clear();
    st.process_c2s(c2s, out);
    assert(out.size() == 8 && rd_u32(out.data()) == 60 && (rd_u32(out.data() + 4) & 0xffffu) == 6u);
    assert(st.synth_s2c.size() == 8 && rd_u32(st.synth_s2c.data()) == 99 &&
           (rd_u32(st.synth_s2c.data() + 4) & 0xffffu) == 0u);

    // Unmap: attach(0) & destroy() ALWAYS forwarded even while frozen, firing on_live_unmap
    c2s.assign(20 + 8, 0);
    wr_u32(c2s.data(), 60);
    wr_u32(c2s.data() + 4, (20u << 16) | 1u);  // attach(0)
    wr_u32(c2s.data() + 20, 60);
    wr_u32(c2s.data() + 24, (8u << 16) | 0u);  // destroy
    out.clear();
    st.process_c2s(c2s, out);
    assert(out.size() == 28 && unmap_cnt == 2 && st.wl_surfaces.count(60) == 0 &&
           st.wl_shell_surfaces.count(61) == 0);
  }

  // --- Case 4: Reserved delete_id qt_extended_surface injection, visibility/close/raise &
  //             set_toplevel fullscreen configure synthesis ---
  {
    WireState st;
    st.prefer_wl_shell = true;
    st.registry_id = 2;
    st.target_shell_w = 1080;
    st.target_shell_h = 2400;
    std::vector<int32_t> live_vis;
    int live_closes = 0;
    st.on_live_visibility = [&](int32_t v) { live_vis.push_back(v); };
    st.on_live_close = [&]() { ++live_closes; };

    // Server advertises qt_surface_extension (gname=7) and wl_shell (gname=14)
    std::vector<uint8_t> s2c, sout;
    auto g1 = make_global_event(2, 7, "qt_surface_extension", 1);
    auto g2 = make_global_event(2, 14, "wl_shell", 1);
    s2c.insert(s2c.end(), g1.begin(), g1.end());
    s2c.insert(s2c.end(), g2.begin(), g2.end());
    st.process_s2c(s2c, sout);
    assert(st.qt_surface_ext_global == 7);

    // Server sends delete_id(3) and delete_id(4) (freed sync callbacks):
    // proxy swallows BOTH, immediately binds qt_surface_extension with id=3, and reserves id=4.
    auto make_del = [](uint32_t id) {
      std::vector<uint8_t> m(12, 0);
      wr_u32(m.data(), 1);
      wr_u32(m.data() + 4, (12u << 16) | 1u);
      wr_u32(m.data() + 8, id);
      return m;
    };
    s2c = make_del(3);
    auto d4 = make_del(4);
    s2c.insert(s2c.end(), d4.begin(), d4.end());
    sout.clear();
    st.synth_c2s.clear();
    st.process_s2c(s2c, sout);
    assert(sout.empty());
    assert(st.qt_surface_ext_id == 3);
    assert(st.reserved_ids.size() == 1 && st.reserved_ids[0] == 4);
    assert(st.synth_c2s.size() == 48 && rd_u32(st.synth_c2s.data()) == 2 &&
           (rd_u32(st.synth_c2s.data() + 4) & 0xffffu) == 0u);

    // Client binds wl_compositor(50) & wl_shell(51), creates surface(60) & shell_surface(61),
    // calls set_toplevel(61) + wl_display.sync(62) -> proxy injects get_extended_surface(4, 60) +
    // orientation_mask(4, 1) and queues initial wl_shell_surface.configure(61, 0, 1080, 2400)
    // to coalesce atomically ahead of Lipstick's wl_callback(62).done (zero 2-packet roundtrip race!).
    auto c2s = make_bind_req(2, 1, "wl_compositor", 3, 50);
    auto bsh = make_bind_req(2, 14, "wl_shell", 1, 51);
    c2s.insert(c2s.end(), bsh.begin(), bsh.end());
    size_t off = c2s.size();
    c2s.resize(off + 12 + 16 + 8 + 12, 0);
    wr_u32(c2s.data() + off, 50);
    wr_u32(c2s.data() + off + 4, (12u << 16) | 0u);
    wr_u32(c2s.data() + off + 8, 60);
    wr_u32(c2s.data() + off + 12, 51);
    wr_u32(c2s.data() + off + 16, (16u << 16) | 0u);
    wr_u32(c2s.data() + off + 20, 61);
    wr_u32(c2s.data() + off + 24, 60);
    wr_u32(c2s.data() + off + 28, 61);
    wr_u32(c2s.data() + off + 32, (8u << 16) | 3u);  // set_toplevel
    wr_u32(c2s.data() + off + 36, 1);
    wr_u32(c2s.data() + off + 40, (12u << 16) | 0u);  // wl_display.sync(62)
    wr_u32(c2s.data() + off + 44, 62);
    std::vector<uint8_t> out;
    st.synth_s2c.clear();
    st.process_c2s(c2s, out);
    assert(st.wl_surf_to_ext[60] == 4 && st.ext_surfs.count(4) == 1);
    assert(st.synth_s2c.empty());
    assert(st.pending_shell_configures.size() == 1 && st.pending_sync_cbs.count(62) == 1);
    // When server replies wl_callback(62).done, proxy prepends configure(61, 1080, 2400) right
    // ahead of done(62) in ONE atomic s2c_out buffer (20 + 12 = 32 bytes)!
    s2c.assign(12, 0);
    wr_u32(s2c.data(), 62);
    wr_u32(s2c.data() + 4, (12u << 16) | 0u);
    wr_u32(s2c.data() + 8, 1u);
    sout.clear();
    st.process_s2c(s2c, sout);
    assert(st.pending_shell_configures.empty() && st.sync_nudges_left == 2);
    assert(sout.size() == 32 && rd_u32(sout.data()) == 61 &&
           static_cast<int32_t>(rd_u32(sout.data() + 12)) == 1080 &&
           static_cast<int32_t>(rd_u32(sout.data() + 16)) == 2400 &&
           rd_u32(sout.data() + 20) == 62 && (rd_u32(sout.data() + 24) & 0xffffu) == 0u);

    // Raise synthesis produces exact 8-byte qt_extended_surface.raise(4)
    auto rmsg = st.build_raise_for_all_ext();
    assert(rmsg.size() == 8 && rd_u32(rmsg.data()) == 4 &&
           rd_u32(rmsg.data() + 4) == ((8u << 16) | 3u));

    // Retain-cover roundtrip barrier: when reserved_ids has a proxy ID (recycle id=5),
    // build_retain_cover_for_all_ext(true, seq=77) appends wl_display.sync(5) and fires
    // on_retain_sync_done(77) when server replies wl_callback.done(5), swallowing done(5)
    // and recycling delete_id(5) back into reserved_ids!
    auto d5 = make_del(5);
    sout.clear();
    st.process_s2c(d5, sout);
    assert(sout.empty() && st.reserved_ids.size() == 1 && st.reserved_ids[0] == 5);
    uint64_t retain_synced_seq = 0;
    st.on_retain_sync_done = [&](uint64_t s) { retain_synced_seq = s; };
    bool awaited_sync = false;
    auto ret_msg = st.build_retain_cover_for_all_ext(true, 77u, &awaited_sync);
    assert(awaited_sync && st.retain_cover_active && st.reserved_ids.empty());
    assert(ret_msg.size() > 12);
    size_t sync_off = ret_msg.size() - 12;
    assert(rd_u32(ret_msg.data() + sync_off) == 1u &&
           rd_u32(ret_msg.data() + sync_off + 4) == ((12u << 16) | 0u) &&
           rd_u32(ret_msg.data() + sync_off + 8) == 5u);
    s2c.assign(12, 0);
    wr_u32(s2c.data(), 5u);
    wr_u32(s2c.data() + 4, (12u << 16) | 0u);  // wl_callback.done(5)
    wr_u32(s2c.data() + 8, 99u);
    auto d5_ret = make_del(5);
    s2c.insert(s2c.end(), d5_ret.begin(), d5_ret.end());
    sout.clear();
    st.process_s2c(s2c, sout);
    assert(sout.empty() && retain_synced_seq == 77u && st.reserved_ids.size() == 1 &&
           st.reserved_ids[0] == 5u);
    // Reset retain_cover=false via roundtrip seq=78 before testing non-retained surface destroy
    awaited_sync = false;
    auto ret_off_msg = st.build_retain_cover_for_all_ext(false, 78u, &awaited_sync);
    assert(awaited_sync && !st.retain_cover_active && st.reserved_ids.empty());
    assert(!ret_off_msg.empty());
    s2c.assign(12, 0);
    wr_u32(s2c.data(), 5u);
    wr_u32(s2c.data() + 4, (12u << 16) | 0u);
    wr_u32(s2c.data() + 8, 100u);
    s2c.insert(s2c.end(), d5_ret.begin(), d5_ret.end());
    sout.clear();
    st.process_s2c(s2c, sout);
    assert(sout.empty() && retain_synced_seq == 78u && st.reserved_ids.size() == 1 &&
           st.reserved_ids[0] == 5u);

    // Server sends qt_extended_surface.onscreen_visibility(4, 5), (4, 3), and close(4):
    // ALL swallowed (never leaked to HWC), callbacks invoked accurately!
    s2c.assign(12 + 12 + 8, 0);
    wr_u32(s2c.data(), 4);
    wr_u32(s2c.data() + 4, (12u << 16) | 0u);
    wr_u32(s2c.data() + 8, 5u);
    wr_u32(s2c.data() + 12, 4);
    wr_u32(s2c.data() + 16, (12u << 16) | 0u);
    wr_u32(s2c.data() + 20, 3u);
    wr_u32(s2c.data() + 24, 4);
    wr_u32(s2c.data() + 28, (8u << 16) | 2u);
    sout.clear();
    st.process_s2c(s2c, sout);
    assert(sout.empty());
    assert(live_vis.size() == 2 && live_vis[0] == 5 && live_vis[1] == 3 && live_closes == 1);

    // Client destroys wl_surface(60) -> ext_id=4 retires; server delete_id(4) recycles it!
    c2s.assign(8, 0);
    wr_u32(c2s.data(), 60);
    wr_u32(c2s.data() + 4, (8u << 16) | 0u);
    out.clear();
    st.process_c2s(c2s, out);
    assert(st.ext_surfs.empty() && st.retired_ext_surfs.count(4) == 1);
    s2c = make_del(4);
    sout.clear();
    st.process_s2c(s2c, sout);
    assert(sout.empty() && st.retired_ext_surfs.empty() && st.reserved_ids.size() == 2 &&
           st.reserved_ids[0] == 5 && st.reserved_ids[1] == 4);
  }

  // --- Case 5: Zero-hotplug wp_viewporter GPU Cover switching (set_source + set_destination +
  //             commit, auto-reset on attach(0), clean wp_viewport.destroy on surface destroy) ---
  {
    WireState st;
    st.prefer_wl_shell = true;
    st.registry_id = 2;
    auto make_del = [](uint32_t id) {
      std::vector<uint8_t> m(12, 0);
      wr_u32(m.data(), 1);
      wr_u32(m.data() + 4, (12u << 16) | 1u);
      wr_u32(m.data() + 8, id);
      return m;
    };

    std::vector<uint8_t> s2c, sout;
    auto g1 = make_global_event(2, 7, "qt_surface_extension", 1);
    auto g2 = make_global_event(2, 14, "wl_shell", 1);
    auto g3 = make_global_event(2, 19, "wp_viewporter", 1);
    s2c.insert(s2c.end(), g1.begin(), g1.end());
    s2c.insert(s2c.end(), g2.begin(), g2.end());
    s2c.insert(s2c.end(), g3.begin(), g3.end());
    st.process_s2c(s2c, sout);
    assert(st.wp_viewporter_global == 19);

    // Reserve 4 recycled IDs (3..6): binds qt_surface_extension(3), wp_viewporter(4), keeps 5,6.
    s2c.clear();
    for (uint32_t id : {3u, 4u, 5u, 6u}) {
      auto d = make_del(id);
      s2c.insert(s2c.end(), d.begin(), d.end());
    }
    sout.clear();
    st.synth_c2s.clear();
    st.process_s2c(s2c, sout);
    assert(sout.empty() && st.qt_surface_ext_id == 3 && st.wp_viewporter_id == 4 &&
           st.reserved_ids.size() == 2);

    // Client binds wl_compositor(50) & wl_shell(51), creates surface(60) & shell_surface(61),
    // calls set_toplevel(61) + attaches buffer(99) -> proxy attaches BOTH ext & wp_viewport!
    auto c2s = make_bind_req(2, 1, "wl_compositor", 3, 50);
    auto bsh = make_bind_req(2, 14, "wl_shell", 1, 51);
    c2s.insert(c2s.end(), bsh.begin(), bsh.end());
    size_t off = c2s.size();
    c2s.resize(off + 12 + 16 + 8 + 20, 0);
    wr_u32(c2s.data() + off, 50);
    wr_u32(c2s.data() + off + 4, (12u << 16) | 0u);
    wr_u32(c2s.data() + off + 8, 60);
    wr_u32(c2s.data() + off + 12, 51);
    wr_u32(c2s.data() + off + 16, (16u << 16) | 0u);
    wr_u32(c2s.data() + off + 20, 61);
    wr_u32(c2s.data() + off + 24, 60);
    wr_u32(c2s.data() + off + 28, 61);
    wr_u32(c2s.data() + off + 32, (8u << 16) | 3u);  // set_toplevel
    wr_u32(c2s.data() + off + 36, 60);
    wr_u32(c2s.data() + off + 40, (20u << 16) | 1u);  // wl_surface.attach(99, 0, 0)
    wr_u32(c2s.data() + off + 44, 99);
    std::vector<uint8_t> out;
    st.process_c2s(c2s, out);
    assert(st.wl_surf_to_vp.count(60) == 1 && st.wl_surf_has_buf.count(60) == 1);
    uint32_t vp_id = st.wl_surf_to_vp[60];

    // Enter 5:8 Cover via wp_viewport: emits set_source(24) + set_destination(16) + commit(8) = 48B
    st.cover_vp_active = true;
    st.cover_vp_x = 0;
    st.cover_vp_y = 72;
    st.cover_vp_w = 1080;
    st.cover_vp_h = 1728;
    st.cover_dst_w = 1080;
    st.cover_dst_h = 1728;
    auto vp_enter = st.build_viewport_update_for_all();
    assert(vp_enter.size() == 48);
    assert(rd_u32(vp_enter.data()) == vp_id && (rd_u32(vp_enter.data() + 4) & 0xffffu) == 1u);
    assert(static_cast<int32_t>(rd_u32(vp_enter.data() + 12)) == 72 * 256);
    assert(static_cast<int32_t>(rd_u32(vp_enter.data() + 20)) == 1728 * 256);
    assert(rd_u32(vp_enter.data() + 24) == vp_id && (rd_u32(vp_enter.data() + 28) & 0xffffu) == 2u);
    assert(static_cast<int32_t>(rd_u32(vp_enter.data() + 36)) == 1728);
    assert(rd_u32(vp_enter.data() + 40) == 60 && (rd_u32(vp_enter.data() + 44) & 0xffffu) == 6u);

    // Exit Cover: unsets source (-256) & destination (-1) + commits in 1 frame
    st.cover_vp_active = false;
    auto vp_exit = st.build_viewport_update_for_all();
    assert(vp_exit.size() == 48);
    assert(static_cast<int32_t>(rd_u32(vp_exit.data() + 8)) == -256);
    assert(static_cast<int32_t>(rd_u32(vp_exit.data() + 32)) == -1);

    // Destroying wl_surface(60) emits wp_viewport.destroy(vp_id) BEFORE wl_surface.destroy(60)
    c2s.assign(8, 0);
    wr_u32(c2s.data(), 60);
    wr_u32(c2s.data() + 4, (8u << 16) | 0u);
    out.clear();
    st.process_c2s(c2s, out);
    assert(out.size() == 16 && rd_u32(out.data()) == vp_id &&
           rd_u32(out.data() + 4) == ((8u << 16) | 0u) && rd_u32(out.data() + 8) == 60);
    assert(st.vp_ids.empty() && st.retired_vp_ids.count(vp_id) == 1);
  }

  // --- Case 6: Client-bound wp_viewporter (Waydroid HWC path): intercept HWC's own wp_viewport,
  //             override set_source/set_destination while in Cover, restore saved state on exit ---
  {
    WireState st;
    st.prefer_wl_shell = true;
    st.registry_id = 2;
    std::vector<uint8_t> s2c, sout;
    auto g1 = make_global_event(2, 14, "wp_viewporter", 1);
    s2c.insert(s2c.end(), g1.begin(), g1.end());
    st.process_s2c(s2c, sout);
    assert(st.wp_viewporter_global == 14);

    // Client binds wp_viewporter(70), wl_compositor(50), creates surf(60), calls get_viewport(71, 60),
    // sets destination(1080, 2400), and attaches buffer(99).
    auto c2s = make_bind_req(2, 14, "wp_viewporter", 1, 70);
    auto bc = make_bind_req(2, 1, "wl_compositor", 3, 50);
    c2s.insert(c2s.end(), bc.begin(), bc.end());
    size_t off = c2s.size();
    c2s.resize(off + 12 + 16 + 16 + 20, 0);
    wr_u32(c2s.data() + off, 50);
    wr_u32(c2s.data() + off + 4, (12u << 16) | 0u);
    wr_u32(c2s.data() + off + 8, 60);
    wr_u32(c2s.data() + off + 12, 70);
    wr_u32(c2s.data() + off + 16, (16u << 16) | 1u);  // wp_viewporter.get_viewport(71, 60)
    wr_u32(c2s.data() + off + 20, 71);
    wr_u32(c2s.data() + off + 24, 60);
    wr_u32(c2s.data() + off + 28, 71);
    wr_u32(c2s.data() + off + 32, (16u << 16) | 2u);  // wp_viewport.set_destination(1080, 2400)
    wr_u32(c2s.data() + off + 36, 1080);
    wr_u32(c2s.data() + off + 40, 2400);
    wr_u32(c2s.data() + off + 44, 60);
    wr_u32(c2s.data() + off + 48, (20u << 16) | 1u);  // wl_surface.attach(99, 0, 0)
    wr_u32(c2s.data() + off + 52, 99);
    std::vector<uint8_t> out;
    st.process_c2s(c2s, out);
    assert(st.client_wp_viewporter_id == 70 && st.client_wl_surf_to_vp[60] == 71);
    assert(st.has_any_viewport());

    // Enter Cover: emits 5:8 set_source + set_destination(1080, 1728) + commit on client's vp 71
    st.cover_vp_active = true;
    st.cover_vp_x = 0;
    st.cover_vp_y = 72;
    st.cover_vp_w = 1080;
    st.cover_vp_h = 1728;
    st.cover_dst_w = 1080;
    st.cover_dst_h = 1728;
    auto enter_req = st.build_viewport_update_for_all();
    assert(enter_req.size() == 48 && rd_u32(enter_req.data()) == 71);

    // If HWC tries to call set_destination(1080, 2400) during Cover, proxy keeps 1080x1728!
    c2s.assign(16, 0);
    wr_u32(c2s.data(), 71);
    wr_u32(c2s.data() + 4, (16u << 16) | 2u);
    wr_u32(c2s.data() + 8, 1080);
    wr_u32(c2s.data() + 12, 2400);
    out.clear();
    st.process_c2s(c2s, out);
    assert(out.size() == 16 && static_cast<int32_t>(rd_u32(out.data() + 12)) == 1728);

    // Exit Cover: restores HWC's saved destination(1080, 2400) + unset source + commit
    st.cover_vp_active = false;
    auto exit_req = st.build_viewport_update_for_all();
    assert(exit_req.size() == 48 && static_cast<int32_t>(rd_u32(exit_req.data() + 36)) == 2400);
  }

  // --- Case 7: Hardware volume key swallow (113/114/115) vs normal key forwarding ---
  {
    WireState st;
    st.wl_keyboards.insert(40);
    std::vector<uint8_t> s2c, sout;
    auto k1 = build_wl_keyboard_key_msg(40, 1, 100, 115u /* KEY_VOLUMEUP */, 1u);
    auto k2 = build_wl_keyboard_key_msg(40, 2, 110, 114u /* KEY_VOLUMEDOWN */, 1u);
    auto k3 = build_wl_keyboard_key_msg(40, 3, 120, 113u /* KEY_MUTE */, 1u);
    auto k4 = build_wl_keyboard_key_msg(40, 4, 130, 28u /* KEY_ENTER */, 1u);
    s2c.insert(s2c.end(), k1.begin(), k1.end());
    s2c.insert(s2c.end(), k2.begin(), k2.end());
    s2c.insert(s2c.end(), k3.begin(), k3.end());
    s2c.insert(s2c.end(), k4.begin(), k4.end());
    st.process_s2c(s2c, sout);
    assert(sout.size() == 24 && rd_u32(sout.data() + 16) == 28u);
  }

  // --- Case 8: Wayland 1.0 wl_data_device bidirectional clipboard ---
  {
    WireState st;
    st.registry_id = 2;
    st.wl_seat_id = 10;
    auto g = make_global_event(2, 3, "wl_data_device_manager", 1);
    std::vector<uint8_t> sout;
    st.process_s2c(g, sout);
    assert(st.wl_ddm_global == 3);
    // Recycle 3 IDs so proxy binds wl_data_device_manager + get_data_device + reserves 1 for source
    auto make_del = [](uint32_t id) {
      std::vector<uint8_t> m(12, 0);
      wr_u32(m.data(), 1);
      wr_u32(m.data() + 4, (12u << 16) | 1u);
      wr_u32(m.data() + 8, id);
      return m;
    };
    std::vector<uint8_t> dels;
    for (uint32_t id : {30u, 31u, 32u}) {
      auto d = make_del(id);
      dels.insert(dels.end(), d.begin(), d.end());
    }
    sout.clear();
    st.synth_c2s.clear();
    st.process_s2c(dels, sout);
    assert(st.wl_ddm_id == 30 && st.wl_data_device_id == 31 && st.reserved_ids.size() == 1);

    // Guest -> Host clipboard creates wl_data_source + 3 offers + set_selection
    auto clip_req = st.build_set_host_clipboard("Hello SailDroid");
    assert(!clip_req.empty() && st.active_data_source_id == 32 && st.own_selection_active);

    // Server calls wl_data_source.send(mime, pipe_wfd): proxy writes "Hello SailDroid" to pipe!
    int pfd[2] = {-1, -1};
    assert(::pipe(pfd) == 0);
    auto send_ev = build_wl_string_msg(32, 1u, "text/plain;charset=utf-8");
    std::vector<int> ev_fds{pfd[1]};
    sout.clear();
    st.process_s2c(send_ev, sout, &ev_fds);
    assert(sout.empty() && ev_fds.empty());
    char rbuf[64] = {};
    ssize_t rn = ::read(pfd[0], rbuf, sizeof(rbuf) - 1);
    ::close(pfd[0]);
    assert(rn > 0 && std::string(rbuf, static_cast<size_t>(rn)) == "Hello SailDroid");
  }

  // --- Case 9: 1:1 API 28 BackGesture recognizer + wl_touch wire interception + chevron render ---
  {
    auto make_touch_down = [](uint32_t oid, uint32_t ser, uint32_t t, uint32_t surf, int32_t id,
                              float x, float y) {
      std::vector<uint8_t> m(32, 0);
      wr_u32(m.data(), oid);
      wr_u32(m.data() + 4, (32u << 16) | 0u);
      wr_u32(m.data() + 8, ser);
      wr_u32(m.data() + 12, t);
      wr_u32(m.data() + 16, surf);
      wr_u32(m.data() + 20, static_cast<uint32_t>(id));
      wr_u32(m.data() + 24, static_cast<uint32_t>(static_cast<int32_t>(x * 256.0f)));
      wr_u32(m.data() + 28, static_cast<uint32_t>(static_cast<int32_t>(y * 256.0f)));
      return m;
    };
    auto make_touch_motion = [](uint32_t oid, uint32_t t, int32_t id, float x, float y) {
      std::vector<uint8_t> m(24, 0);
      wr_u32(m.data(), oid);
      wr_u32(m.data() + 4, (24u << 16) | 2u);
      wr_u32(m.data() + 8, t);
      wr_u32(m.data() + 12, static_cast<uint32_t>(id));
      wr_u32(m.data() + 16, static_cast<uint32_t>(static_cast<int32_t>(x * 256.0f)));
      wr_u32(m.data() + 20, static_cast<uint32_t>(static_cast<int32_t>(y * 256.0f)));
      return m;
    };
    auto make_touch_up = [](uint32_t oid, uint32_t ser, uint32_t t, int32_t id) {
      std::vector<uint8_t> m(20, 0);
      wr_u32(m.data(), oid);
      wr_u32(m.data() + 4, (20u << 16) | 1u);
      wr_u32(m.data() + 8, ser);
      wr_u32(m.data() + 12, t);
      wr_u32(m.data() + 16, static_cast<uint32_t>(id));
      return m;
    };

    // 9a. Left edge inward swipe (>=52dp = 137px at 420dpi) -> arms with haptic + injects KEY_BACK
    WireState st;
    st.disp_w = 1080;
    st.disp_h = 2400;
    st.disp_dpi = 420;
    st.wl_touches.insert(41);
    st.wl_keyboards.insert(40);
    int haptics = 0;
    st.on_back_haptic = [&]() { ++haptics; };

    std::vector<uint8_t> s2c, sout;
    auto td = make_touch_down(41, 1, 1000, 60, 0, 30.0f, 1200.0f);
    auto tf = build_wl_touch_frame_msg(41);
    auto tm = make_touch_motion(41, 1050, 0, 200.0f, 1210.0f);
    auto tu = make_touch_up(41, 2, 1080, 0);
    s2c.insert(s2c.end(), td.begin(), td.end());
    s2c.insert(s2c.end(), tf.begin(), tf.end());
    s2c.insert(s2c.end(), tm.begin(), tm.end());
    s2c.insert(s2c.end(), tf.begin(), tf.end());
    s2c.insert(s2c.end(), tu.begin(), tu.end());
    s2c.insert(s2c.end(), tf.begin(), tf.end());
    st.process_s2c(s2c, sout);
    // Deferred down was never leaked to HWC; only KEY_BACK (158) down + up (48 bytes) emitted!
    assert(haptics == 1 && sout.size() == 48);
    assert(rd_u32(sout.data()) == 40 && rd_u32(sout.data() + 16) == 158u &&
           rd_u32(sout.data() + 20) == 1u);
    assert(rd_u32(sout.data() + 24) == 40 && rd_u32(sout.data() + 40) == 158u &&
           rd_u32(sout.data() + 44) == 0u);

    // 9b. Right edge inward swipe retracted back (<28dp) cancels cleanly with ZERO KEY_BACK
    s2c.clear();
    sout.clear();
    td = make_touch_down(41, 3, 2000, 60, 0, 1050.0f, 1200.0f);
    tm = make_touch_motion(41, 2040, 0, 880.0f, 1205.0f);
    auto tm_back = make_touch_motion(41, 2080, 0, 1030.0f, 1205.0f);
    tu = make_touch_up(41, 4, 2100, 0);
    s2c.insert(s2c.end(), td.begin(), td.end());
    s2c.insert(s2c.end(), tm.begin(), tm.end());
    s2c.insert(s2c.end(), tm_back.begin(), tm_back.end());
    s2c.insert(s2c.end(), tu.begin(), tu.end());
    st.process_s2c(s2c, sout);
    assert(haptics == 2 && sout.empty());

    // 9c. Quick edge tap flushes deferred down + frame BEFORE forwarding up!
    s2c.clear();
    sout.clear();
    td = make_touch_down(41, 5, 3000, 60, 0, 35.0f, 1200.0f);
    tu = make_touch_up(41, 6, 3040, 0);
    s2c.insert(s2c.end(), td.begin(), td.end());
    s2c.insert(s2c.end(), tf.begin(), tf.end());
    s2c.insert(s2c.end(), tu.begin(), tu.end());
    s2c.insert(s2c.end(), tf.begin(), tf.end());
    st.process_s2c(s2c, sout);
    // Expect: deferred down(32) + synth frame(8) + up(20) + frame(8) = 68 bytes
    assert(sout.size() == 68 && (rd_u32(sout.data() + 4) & 0xffffu) == 0u &&
           (rd_u32(sout.data() + 44) & 0xffffu) == 1u);

    // 9d. Top 48dp exclusion passes through untouched (never defers or arms)
    s2c.clear();
    sout.clear();
    td = make_touch_down(41, 7, 4000, 60, 0, 20.0f, 50.0f);
    tu = make_touch_up(41, 8, 4030, 0);
    s2c.insert(s2c.end(), td.begin(), td.end());
    s2c.insert(s2c.end(), tu.begin(), tu.end());
    st.process_s2c(s2c, sout);
    assert(sout.size() == 52 && !st.back_gesture.is_active());

    // 9e. Back indicator chevron renderer produces valid non-zero ARGB pixels for both sides
    std::vector<uint32_t> px(static_cast<size_t>(kBackIndW) * kBackIndH, 0);
    render_back_indicator_argb(px.data(), BackGesture::kSideLeft, 1.0f, true);
    int lit_left = 0;
    for (uint32_t c : px) if ((c >> 24) > 0) ++lit_left;
    render_back_indicator_argb(px.data(), BackGesture::kSideRight, 0.7f, false);
    int lit_right = 0;
    for (uint32_t c : px) if ((c >> 24) > 0) ++lit_right;
    assert(lit_left > 2000 && lit_right > 1500);

    // 9f. Back indicator subsurface places above HWC child subsurface & commits parent_surf (P0-3)
    WireState bst;
    bst.registry_id = 2;
    bst.wl_compositor_id = 50;
    bst.wl_surfaces.insert(60);
    bst.wl_surfaces.insert(65);
    bst.client_parent_top_child[60] = 65;
    bst.wl_subcompositor_global = 8;
    bst.wl_shm_global = 9;
    for (uint32_t id = 100; id <= 115; ++id) {
      bst.proxy_owned_ids.insert(id);
      bst.reserved_ids.push_back(id);
    }
    std::vector<uint8_t> bc2s;
    std::vector<int> bfds;
    bst.update_back_indicator(60, BackGesture::kSideRight, 1200, 1.0f, true, bc2s, bfds);
    assert(bst.back_ind_visible && bst.back_ind_sub_id != 0 && bfds.size() == 1);
    for (int f : bfds) ::close(f);
    bfds.clear();
    // Verify wire contains wl_subsurface.place_above(back_ind_sub_id, 65) and trailing commit(60)
    bool saw_place_above_child = false;
    bool saw_parent_commit = false;
    size_t boff = 0;
    while (boff + 8 <= bc2s.size()) {
      uint32_t boid = rd_u32(bc2s.data() + boff);
      uint32_t bsz_op = rd_u32(bc2s.data() + boff + 4);
      uint32_t bsz = bsz_op >> 16;
      uint16_t bop = static_cast<uint16_t>(bsz_op & 0xffffu);
      if (boid == bst.back_ind_sub_id && bop == 2u && bsz == 12u &&
          rd_u32(bc2s.data() + boff + 8) == 65u) {
        saw_place_above_child = true;
      }
      if (boid == 60u && bop == 6u && bsz == 8u) saw_parent_commit = true;
      boff += bsz;
    }
    assert(saw_place_above_child && saw_parent_commit);
    bc2s.clear();
    bst.hide_back_indicator(bc2s);
    assert(!bst.back_ind_visible);
    // hide_back_indicator must end with wl_surface.commit(60)
    assert(bc2s.size() >= 8 && rd_u32(bc2s.data() + bc2s.size() - 8) == 60u &&
           (rd_u32(bc2s.data() + bc2s.size() - 4) & 0xffffu) == 6u);
  }

  // --- Case 10: HWC multi-thread wl_display_roundtrip deadlock immunity (ping/pong watchdog +
  //              wl_touch.frame fallback), on_live_presented gating, and Lipstick place_above guard ---
  {
    WireState st;
    st.prefer_wl_shell = true;
    st.registry_id = 2;
    st.target_shell_w = 1080;
    st.target_shell_h = 2400;
    int map_cnt = 0;
    int presented_cnt = 0;
    st.on_live_map = [&]() { ++map_cnt; };
    st.on_live_presented = [&]() { ++presented_cnt; };

    // Advertise qt_surface_extension, wl_shell, wl_subcompositor, wl_seat & reserve IDs
    std::vector<uint8_t> s2c, sout;
    for (auto &ev : {make_global_event(2, 7, "qt_surface_extension", 1),
                     make_global_event(2, 14, "wl_shell", 1),
                     make_global_event(2, 8, "wl_subcompositor", 1),
                     make_global_event(2, 9, "wl_shm", 1),
                     make_global_event(2, 10, "wl_seat", 4)}) {
      s2c.insert(s2c.end(), ev.begin(), ev.end());
    }
    st.process_s2c(s2c, sout);
    assert(st.seen_qt_surface_ext);
    for (uint32_t id = 100; id <= 115; ++id) {
      st.proxy_owned_ids.insert(id);
      st.reserved_ids.push_back(id);
    }

    // Bind compositor(50), wl_shell(51), subcompositor(52), seat(53) -> get_touch(54)
    auto c2s = make_bind_req(2, 1, "wl_compositor", 3, 50);
    for (auto &b : {make_bind_req(2, 14, "wl_shell", 1, 51),
                    make_bind_req(2, 8, "wl_subcompositor", 1, 52),
                    make_bind_req(2, 10, "wl_seat", 4, 53)}) {
      c2s.insert(c2s.end(), b.begin(), b.end());
    }
    size_t off = c2s.size();
    c2s.resize(off + 12, 0);
    wr_u32(c2s.data() + off, 53);
    wr_u32(c2s.data() + off + 4, (12u << 16) | 2u);  // wl_seat.get_touch(54)
    wr_u32(c2s.data() + off + 8, 54);
    std::vector<uint8_t> out;
    st.process_c2s(c2s, out);
    assert(st.wl_touches.count(54) == 1);

    // 10a. When NO toplevel exists (e.g. clipboard getClipboardData roundtrip), watchdog emits
    //      harmless wl_touch.frame(54) fallback!
    c2s.assign(12, 0);
    wr_u32(c2s.data(), 1);
    wr_u32(c2s.data() + 4, (12u << 16) | 0u);  // wl_display.sync(70)
    wr_u32(c2s.data() + 8, 70);
    out.clear();
    st.process_c2s(c2s, out);
    s2c.assign(12, 0);
    wr_u32(s2c.data(), 70);
    wr_u32(s2c.data() + 4, (12u << 16) | 0u);  // wl_callback(70).done
    wr_u32(s2c.data() + 8, 1u);
    sout.clear();
    st.process_s2c(s2c, sout);
    assert(st.sync_nudges_left == 2);
    std::vector<uint8_t> nudge;
    auto t_future = std::chrono::steady_clock::now() + std::chrono::milliseconds(60);
    assert(st.build_roundtrip_nudge_if_due(t_future, nudge));
    assert(nudge.size() == 8 && rd_u32(nudge.data()) == 54 &&
           rd_u32(nudge.data() + 4) == ((8u << 16) | 3u));  // wl_touch.frame

    // 10b. Create root surf(60), shell_surf(61), set_toplevel(61), sync(71):
    //      on_live_map fires immediately, on_live_presented MUST stay 0!
    c2s.assign(12 + 16 + 8 + 12, 0);
    wr_u32(c2s.data(), 50);
    wr_u32(c2s.data() + 4, (12u << 16) | 0u);
    wr_u32(c2s.data() + 8, 60);
    wr_u32(c2s.data() + 12, 51);
    wr_u32(c2s.data() + 16, (16u << 16) | 0u);
    wr_u32(c2s.data() + 20, 61);
    wr_u32(c2s.data() + 24, 60);
    wr_u32(c2s.data() + 28, 61);
    wr_u32(c2s.data() + 32, (8u << 16) | 3u);  // set_toplevel
    wr_u32(c2s.data() + 36, 1);
    wr_u32(c2s.data() + 40, (12u << 16) | 0u);  // wl_display.sync(71)
    wr_u32(c2s.data() + 44, 71);
    out.clear();
    st.process_c2s(c2s, out);
    assert(map_cnt == 1 && presented_cnt == 0 && st.toplevel_shell_surfaces.count(61) == 1);
    assert(st.sync_nudges_left == 0);  // real c2s canceled previous clipboard nudge

    // wl_callback(71).done flushes configure + arms ping nudge on shell_surf(61)
    s2c.assign(12, 0);
    wr_u32(s2c.data(), 71);
    wr_u32(s2c.data() + 4, (12u << 16) | 0u);
    wr_u32(s2c.data() + 8, 2u);
    sout.clear();
    st.process_s2c(s2c, sout);
    assert(sout.size() == 32 && st.sync_nudges_left == 2);
    nudge.clear();
    assert(st.build_roundtrip_nudge_if_due(
        std::chrono::steady_clock::now() + std::chrono::milliseconds(60), nudge));
    assert(nudge.size() == 12 && rd_u32(nudge.data()) == 61 &&
           rd_u32(nudge.data() + 4) == ((12u << 16) | 0u) &&
           rd_u32(nudge.data() + 8) == kMagicPingSerial);
    assert(st.sync_nudges_left == 1);

    // Client replies wl_shell_surface.pong(61, kMagicPingSerial): MUST be swallowed (out empty)
    // AND MUST NOT clear remaining sync_nudges_left!
    c2s.assign(12, 0);
    wr_u32(c2s.data(), 61);
    wr_u32(c2s.data() + 4, (12u << 16) | 0u);
    wr_u32(c2s.data() + 8, kMagicPingSerial);
    out.clear();
    st.process_c2s(c2s, out);
    assert(out.empty() && st.sync_nudges_left == 1);

    // 10c. on_live_presented ignores commit #1 (1x1 probe) & commit #2 (1x1 black bg) even after
    //      wl_keyboard.enter (with ext_surfs attached — matching Lipstick's initial fullscreen map!),
    //      and fires IMMEDIATELY when child layer subsurface(65) attaches DMA-BUF & commits!
    uint32_t ext_id = st.wl_surf_to_ext[60];
    assert(ext_id != 0);
    st.wl_keyboards.insert(55);
    s2c.assign(20, 0);
    wr_u32(s2c.data(), 55);
    wr_u32(s2c.data() + 4, (20u << 16) | 1u);  // wl_keyboard.enter(serial=9, surf=60, keys=[])
    wr_u32(s2c.data() + 8, 9u);
    wr_u32(s2c.data() + 12, 60u);
    wr_u32(s2c.data() + 16, 0u);
    sout.clear();
    st.process_s2c(s2c, sout);
    assert(st.live_vis_fg && presented_cnt == 0);
    // Commit #1 (1x1 probe) + Commit #2 (1x1 bg): still NOT presented!
    auto make_attach_commit = [](uint32_t surf, uint32_t buf) {
      std::vector<uint8_t> m(28, 0);
      wr_u32(m.data(), surf);
      wr_u32(m.data() + 4, (20u << 16) | 1u);
      wr_u32(m.data() + 8, buf);
      wr_u32(m.data() + 20, surf);
      wr_u32(m.data() + 24, (8u << 16) | 6u);
      return m;
    };
    c2s = make_attach_commit(60, 80);
    auto ac2 = make_attach_commit(60, 81);
    c2s.insert(c2s.end(), ac2.begin(), ac2.end());
    out.clear();
    st.process_c2s(c2s, out);
    assert(st.live_root_buf_commits == 2 && presented_cnt == 0 && st.sync_nudges_left == 0);
    // Child layer subsurface(65) created under parent(60), attaches DMA-BUF(82) & commits -> FIRES!
    c2s.assign(12 + 20, 0);
    wr_u32(c2s.data(), 50);
    wr_u32(c2s.data() + 4, (12u << 16) | 0u);  // create_surface(65)
    wr_u32(c2s.data() + 8, 65);
    wr_u32(c2s.data() + 12, 52);
    wr_u32(c2s.data() + 16, (20u << 16) | 1u);  // get_subsurface(66, 65, 60)
    wr_u32(c2s.data() + 20, 66);
    wr_u32(c2s.data() + 24, 65);
    wr_u32(c2s.data() + 28, 60);
    auto ac3 = make_attach_commit(65, 82);
    c2s.insert(c2s.end(), ac3.begin(), ac3.end());
    out.clear();
    st.process_c2s(c2s, out);
    assert(presented_cnt == 1);

    // 10d. On Lipstick (seen_qt_surface_ext == true), update_back_indicator MUST NOT emit
    //      wl_subsurface.place_above (which Lipstick logs as unimplemented)!
    std::vector<uint8_t> lc2s;
    std::vector<int> lfds;
    st.update_back_indicator(60, BackGesture::kSideLeft, 1200, 1.0f, true, lc2s, lfds);
    for (int f : lfds) ::close(f);
    assert(st.back_ind_visible && st.back_ind_sub_id != 0);
    bool saw_place_above_on_lipstick = false;
    size_t loff = 0;
    while (loff + 8 <= lc2s.size()) {
      uint32_t loid = rd_u32(lc2s.data() + loff);
      uint32_t lsz_op = rd_u32(lc2s.data() + loff + 4);
      uint32_t lsz = lsz_op >> 16;
      uint16_t lop = static_cast<uint16_t>(lsz_op & 0xffffu);
      if (loid == st.back_ind_sub_id && lop == 2u) saw_place_above_on_lipstick = true;
      loff += lsz;
    }
    assert(!saw_place_above_on_lipstick);

    // 10e. When Lipstick emits live_ext_vis(0) (StackLayer holding new live surface hidden
    //      behind a closing card), wl_keyboard.enter MUST NOT prematurely fire live_presented
    //      until real live_ext_vis(5) arrives from StackLayer.onClosed()!
    {
      WireState st2;
      int pres2 = 0;
      st2.on_live_presented = [&]() { ++pres2; };
      st2.wl_surfaces.insert(70);
      st2.wl_shell_surfaces.insert(71);
      st2.wl_shell_to_wl_surf[71] = 70;
      st2.wl_keyboards.insert(72);
      st2.ext_surfs.insert(73);
      st2.wl_surf_to_ext[70] = 73;
      st2.live_root_surf = 70;
      st2.live_has_real_frame = true;

      // Step 1: Lipstick sends ext_vis=0 -> sets live_ext_occluded
      std::vector<uint8_t> s2c(12, 0), s2c_out;
      wr_u32(s2c.data(), 73);
      wr_u32(s2c.data() + 4, (12u << 16) | 0u);
      wr_u32(s2c.data() + 8, 0u);
      st2.process_s2c(s2c, s2c_out);
      assert(st2.live_ext_occluded && !st2.live_vis_fg && pres2 == 0);

      // Step 2: Lipstick sends wl_keyboard.enter(serial, surf=70, keys=empty) -> MUST NOT fire!
      s2c.assign(20, 0);
      wr_u32(s2c.data(), 72);
      wr_u32(s2c.data() + 4, (20u << 16) | 1u);
      wr_u32(s2c.data() + 8, 1u);
      wr_u32(s2c.data() + 12, 70u);
      wr_u32(s2c.data() + 16, 0u);
      st2.process_s2c(s2c, s2c_out);
      assert(pres2 == 0 && !st2.live_vis_fg);

      // Step 3: StackLayer.onClosed() emits ext_vis=5 -> clears live_ext_occluded and fires!
      s2c.assign(12, 0);
      wr_u32(s2c.data(), 73);
      wr_u32(s2c.data() + 4, (12u << 16) | 0u);
      wr_u32(s2c.data() + 8, 5u);
      st2.process_s2c(s2c, s2c_out);
      assert(!st2.live_ext_occluded && st2.live_vis_fg && pres2 == 1);
    }

    // 10f. Verify qt_extended_surface.update_generic_property("SAILFISH_RETAIN_COVER", bool)
    //      wire encoding (opcode 0, padded string, 6-byte Qt5 QDataStream QVariant(bool)).
    {
      WireState st3;
      st3.ext_surfs.insert(77);
      auto msg_t = st3.build_retain_cover_for_all_ext(true);
      assert(msg_t.size() == 8 + 4 + 24 + 4 + 8);
      assert(rd_u32(msg_t.data()) == 77u);
      assert((rd_u32(msg_t.data() + 4) & 0xffffu) == 0u);
      assert((rd_u32(msg_t.data() + 4) >> 16) == msg_t.size());
      assert(rd_u32(msg_t.data() + 8) == 22u);  // strlen("SAILFISH_RETAIN_COVER") + 1
      assert(std::string(reinterpret_cast<const char *>(msg_t.data() + 12)) ==
             "SAILFISH_RETAIN_COVER");
      size_t aoff = 12 + 24;
      assert(rd_u32(msg_t.data() + aoff) == 6u);
      assert(msg_t[aoff + 4 + 3] == 1u && msg_t[aoff + 4 + 4] == 0u && msg_t[aoff + 4 + 5] == 1u);
      auto msg_f = st3.build_retain_cover_for_all_ext(false);
      assert(msg_f[aoff + 4 + 5] == 0u);
    }

    // 10g. Deferred wl_surface.destroy when retain_cover_active==true + one-shot
    //      on_before_first_attach hook for atomic Switcher slot takeover.
    {
      WireState st4;
      int unmap4 = 0;
      int before_attach4 = 0;
      int first_commit4 = 0;
      st4.on_live_unmap = [&]() { ++unmap4; };
      st4.on_before_first_attach = [&]() { ++before_attach4; };
      st4.on_live_first_commit = [&]() { ++first_commit4; };
      st4.wl_surfaces.insert(80);
      st4.wl_shell_surfaces.insert(81);
      st4.wl_shell_to_wl_surf[81] = 80;
      st4.wl_surf_to_pkg[80] = "com.example.alpha";
      st4.ext_surfs.insert(82);
      st4.wl_surf_to_ext[80] = 82;
      st4.live_root_surf = 80;

      // First non-null attach fires on_before_first_attach ONCE; first commit fires
      // on_live_first_commit ONCE; subsequent attach/commit do NOT re-fire either hook.
      auto make_att = [](uint32_t s, uint32_t b) {
        std::vector<uint8_t> m(28, 0);
        wr_u32(m.data(), s);
        wr_u32(m.data() + 4, (20u << 16) | 1u);
        wr_u32(m.data() + 8, b);
        wr_u32(m.data() + 20, s);
        wr_u32(m.data() + 24, (8u << 16) | 6u);
        return m;
      };
      std::vector<uint8_t> a1 = make_att(80, 90), aout;
      st4.process_c2s(a1, aout);
      assert(before_attach4 == 1 && first_commit4 == 1 && aout.size() == 28);
      std::vector<uint8_t> a2 = make_att(80, 91);
      aout.clear();
      st4.process_c2s(a2, aout);
      assert(before_attach4 == 1 && first_commit4 == 1 && aout.size() == 28);

      // Arm SAILFISH_RETAIN_COVER=true -> wl_surface.destroy(80) MUST be rewritten into
      // attach(80, 0, 0, 0) [20B] + commit(80) [8B] = 28B, fire on_live_unmap, and queue 80.
      auto rmsg = st4.build_retain_cover_for_all_ext(true);
      assert(!rmsg.empty() && st4.retain_cover_active);
      std::vector<uint8_t> dreq(8, 0), dout;
      wr_u32(dreq.data(), 80);
      wr_u32(dreq.data() + 4, (8u << 16) | 0u);
      st4.process_c2s(dreq, dout);
      assert(!st4.retain_cover_active && unmap4 == 1);
      assert(dout.size() == 28);
      assert(rd_u32(dout.data()) == 80u && (rd_u32(dout.data() + 4) & 0xffffu) == 1u &&
             rd_u32(dout.data() + 8) == 0u);
      assert(rd_u32(dout.data() + 20) == 80u && (rd_u32(dout.data() + 24) & 0xffffu) == 6u);
      assert(st4.deferred_destroy_by_pkg["com.example.alpha"].size() == 1 &&
             st4.deferred_destroy_by_pkg["com.example.alpha"][0] == 80u);

      // flush_deferred_destroys_for emits exact 8-byte wl_surface.destroy(80) and clears queue.
      auto fmsg = st4.flush_deferred_destroys_for("com.example.alpha");
      assert(fmsg.size() == 8 && rd_u32(fmsg.data()) == 80u &&
             rd_u32(fmsg.data() + 4) == ((8u << 16) | 0u));
      assert(st4.deferred_destroy_by_pkg.empty());

      // When retain_cover_active==false, wl_surface.destroy(85) passes straight through (8B).
      st4.wl_surfaces.insert(85);
      st4.wl_shell_surfaces.insert(86);
      st4.wl_shell_to_wl_surf[86] = 85;
      st4.ext_surfs.insert(87);
      st4.wl_surf_to_ext[85] = 87;
      (void)st4.build_retain_cover_for_all_ext(false);
      assert(!st4.retain_cover_active);
      dreq.assign(8, 0);
      wr_u32(dreq.data(), 85);
      wr_u32(dreq.data() + 4, (8u << 16) | 0u);
      dout.clear();
      st4.process_c2s(dreq, dout);
      assert(dout.size() == 8 && rd_u32(dout.data()) == 85u &&
             rd_u32(dout.data() + 4) == ((8u << 16) | 0u));
      assert(st4.deferred_destroy_by_pkg.empty() && unmap4 == 2);
    }

    // --- Case 9: Protocol-adaptive wl_output.mode refresh cap (CPU wl_shm vs zwp_linux_dmabuf) ---
    {
      auto make_output_mode = [](uint32_t out_id, uint32_t flags, int32_t w, int32_t h,
                                 int32_t refresh_mhz) {
        std::vector<uint8_t> ev(24, 0);
        wr_u32(ev.data() + 0, out_id);
        wr_u32(ev.data() + 4, (24u << 16) | 1u);  // wl_output.mode opcode=1
        wr_u32(ev.data() + 8, flags);
        wr_u32(ev.data() + 12, static_cast<uint32_t>(w));
        wr_u32(ev.data() + 16, static_cast<uint32_t>(h));
        wr_u32(ev.data() + 20, static_cast<uint32_t>(refresh_mhz));
        return ev;
      };

      // 9a. Compositor WITHOUT zwp_linux_dmabuf_v1 (CPU wl_shm path): 120Hz capped -> 60Hz, 60Hz unchanged
      WireState st_shm;
      st_shm.registry_id = 2;
      auto g_out = make_global_event(2, 11, "wl_output", 2);
      std::vector<uint8_t> sout;
      st_shm.process_s2c(g_out, sout);
      assert(st_shm.wl_output_global == 11 && !st_shm.seen_linux_dmabuf);

      auto b_out = make_bind_req(2, 11, "wl_output", 2, 70);
      std::vector<uint8_t> cout;
      st_shm.process_c2s(b_out, cout);
      assert(st_shm.wl_outputs.count(70) == 1);

      auto ev120 = make_output_mode(70, 3u, 1080, 2400, 120000);
      sout.clear();
      st_shm.process_s2c(ev120, sout);
      assert(sout.size() == 24 && static_cast<int32_t>(rd_u32(sout.data() + 12)) == 1080 &&
             static_cast<int32_t>(rd_u32(sout.data() + 16)) == 2400 &&
             static_cast<int32_t>(rd_u32(sout.data() + 20)) == 60000);

      auto ev60 = make_output_mode(70, 3u, 1080, 2400, 60000);
      sout.clear();
      st_shm.process_s2c(ev60, sout);
      assert(sout.size() == 24 && static_cast<int32_t>(rd_u32(sout.data() + 20)) == 60000);

      // 9b. Compositor WITH zwp_linux_dmabuf_v1 (zero-copy GPU path): 120Hz passes through uncapped
      WireState st_dma;
      st_dma.registry_id = 2;
      auto g_dma = make_global_event(2, 9, "zwp_linux_dmabuf_v1", 3);
      auto g_out2 = make_global_event(2, 11, "wl_output", 2);
      std::vector<uint8_t> s_all;
      s_all.insert(s_all.end(), g_dma.begin(), g_dma.end());
      s_all.insert(s_all.end(), g_out2.begin(), g_out2.end());
      sout.clear();
      st_dma.process_s2c(s_all, sout);
      assert(st_dma.seen_linux_dmabuf && st_dma.wl_output_global == 11);

      auto b_out2 = make_bind_req(2, 11, "wl_output", 2, 71);
      cout.clear();
      st_dma.process_c2s(b_out2, cout);
      auto ev120_dma = make_output_mode(71, 3u, 1080, 2400, 120000);
      sout.clear();
      st_dma.process_s2c(ev120_dma, sout);
      assert(sout.size() == 24 && static_cast<int32_t>(rd_u32(sout.data() + 20)) == 120000);

      // 9c. Compositor WITH libhybris android_wlegl (SFOS zero-copy GPU path): 120Hz passes through uncapped
      WireState st_wlegl;
      st_wlegl.registry_id = 2;
      auto g_wlegl = make_global_event(2, 10, "android_wlegl", 2);
      auto g_out3 = make_global_event(2, 11, "wl_output", 2);
      std::vector<uint8_t> s_wlegl;
      s_wlegl.insert(s_wlegl.end(), g_wlegl.begin(), g_wlegl.end());
      s_wlegl.insert(s_wlegl.end(), g_out3.begin(), g_out3.end());
      sout.clear();
      st_wlegl.process_s2c(s_wlegl, sout);
      assert(st_wlegl.seen_android_wlegl && st_wlegl.wl_output_global == 11);
      auto b_out3 = make_bind_req(2, 11, "wl_output", 2, 72);
      cout.clear();
      st_wlegl.process_c2s(b_out3, cout);
      auto ev120_wlegl = make_output_mode(72, 3u, 1080, 2400, 120000);
      sout.clear();
      st_wlegl.process_s2c(ev120_wlegl, sout);
      assert(sout.size() == 24 && static_cast<int32_t>(rd_u32(sout.data() + 20)) == 120000);
    }

    // --- Case 11: Wire-level stale initial FramebufferSurface commit dropper on cross-app switch ---
    {
      WireState st_skip;
      st_skip.prefer_wl_shell = true;
      st_skip.registry_id = 2;
      st_skip.armed_skip_commits = 2;
      int before_att = 0, first_cm = 0, pres = 0;
      st_skip.on_before_first_attach = [&]() { ++before_att; };
      st_skip.on_live_first_commit = [&]() { ++first_cm; };
      st_skip.on_live_presented = [&]() { ++pres; };

      auto c2s_init = make_bind_req(2, 1, "wl_compositor", 3, 50);
      auto bsh = make_bind_req(2, 14, "wl_shell", 1, 51);
      c2s_init.insert(c2s_init.end(), bsh.begin(), bsh.end());
      size_t ioff = c2s_init.size();
      c2s_init.resize(ioff + 12 + 16 + 8, 0);
      wr_u32(c2s_init.data() + ioff, 50);
      wr_u32(c2s_init.data() + ioff + 4, (12u << 16) | 0u);  // create_surface(60)
      wr_u32(c2s_init.data() + ioff + 8, 60);
      wr_u32(c2s_init.data() + ioff + 12, 51);
      wr_u32(c2s_init.data() + ioff + 16, (16u << 16) | 0u);  // get_shell_surface(61, 60)
      wr_u32(c2s_init.data() + ioff + 20, 61);
      wr_u32(c2s_init.data() + ioff + 24, 60);
      wr_u32(c2s_init.data() + ioff + 28, 61);
      wr_u32(c2s_init.data() + ioff + 32, (8u << 16) | 3u);  // set_toplevel(61)
      std::vector<uint8_t> out_s;
      st_skip.process_c2s(c2s_init, out_s);
      assert(st_skip.live_root_surf == 60 && st_skip.skip_initial_commits == 2);

      auto make_full_frame = [](uint32_t surf, uint32_t cb_id, uint32_t buf_id, uint16_t dmg_op) {
        std::vector<uint8_t> m(12 + 20 + 24 + 8, 0);
        // wl_surface.frame(cb_id): op=3, 12B
        wr_u32(m.data() + 0, surf);
        wr_u32(m.data() + 4, (12u << 16) | 3u);
        wr_u32(m.data() + 8, cb_id);
        // wl_surface.attach(buf_id, 0, 0): op=1, 20B
        wr_u32(m.data() + 12, surf);
        wr_u32(m.data() + 16, (20u << 16) | 1u);
        wr_u32(m.data() + 20, buf_id);
        // wl_surface.damage / damage_buffer: op=2 or 9, 24B
        wr_u32(m.data() + 32, surf);
        wr_u32(m.data() + 36, (24u << 16) | static_cast<uint32_t>(dmg_op));
        wr_u32(m.data() + 48, 1080u);
        wr_u32(m.data() + 52, 2400u);
        // wl_surface.commit(): op=6, 8B
        wr_u32(m.data() + 56, surf);
        wr_u32(m.data() + 60, (8u << 16) | 6u);
        return m;
      };

      // Stale Frame #1 (cb=90, buf=80) & Stale Frame #2 (cb=91, buf=81):
      // attach, damage, and commit MUST be swallowed; frame(90/91) rewritten to wl_display.sync(90/91);
      // wl_buffer.release(80/81) synthesized back to client!
      auto f1 = make_full_frame(60, 90, 80, 2u);
      auto f2 = make_full_frame(60, 91, 81, 9u);
      std::vector<uint8_t> stale_batch = f1;
      stale_batch.insert(stale_batch.end(), f2.begin(), f2.end());
      out_s.clear();
      st_skip.synth_s2c.clear();
      st_skip.process_c2s(stale_batch, out_s);
      assert(st_skip.skip_initial_commits == 0 && st_skip.live_root_skipped_commits == 2);
      assert(!st_skip.wl_surf_has_buf.count(60));
      assert(before_att == 0 && first_cm == 0 && pres == 0);
      assert(out_s.size() == 24);
      assert(rd_u32(out_s.data() + 0) == 1u && rd_u32(out_s.data() + 4) == ((12u << 16) | 0u) &&
             rd_u32(out_s.data() + 8) == 90u);
      assert(rd_u32(out_s.data() + 12) == 1u && rd_u32(out_s.data() + 16) == ((12u << 16) | 0u) &&
             rd_u32(out_s.data() + 20) == 91u);
      assert(!st_skip.pending_sync_cbs.count(90) && !st_skip.pending_sync_cbs.count(91));
      assert(st_skip.synth_s2c.size() == 16);
      assert(rd_u32(st_skip.synth_s2c.data() + 0) == 80u &&
             rd_u32(st_skip.synth_s2c.data() + 8) == 81u);

      // Fresh Frame #3 (cb=92, buf=82) after foreground focus: forwarded intact (64B) and
      // immediately fires on_before_first_attach, on_live_first_commit, AND on_live_presented!
      st_skip.live_vis_fg = true;
      auto f3 = make_full_frame(60, 92, 82, 2u);
      out_s.clear();
      st_skip.synth_s2c.clear();
      st_skip.process_c2s(f3, out_s);
      assert(out_s.size() == 64 && st_skip.synth_s2c.empty());
      assert(st_skip.wl_surf_has_buf.count(60) == 1);
      assert(before_att == 1 && first_cm == 1 && pres == 1);
    }

    // --- Case 12: Self-healing lifecycle guards & recycled-ID priority ---
    {
      // 12a. Recycled ID priority: with only 4 recycled IDs available, try_bind_and_attach_all
      //      MUST bind & attach qt_extended_surface + wp_viewport onto the shell surface BEFORE
      //      consuming IDs on clipboard / back-chevron globals!
      WireState st_prio;
      st_prio.registry_id = 2;
      st_prio.qt_surface_ext_global = 21;
      st_prio.wp_viewporter_global = 22;
      st_prio.wl_ddm_global = 23;
      st_prio.wl_subcompositor_global = 24;
      st_prio.wl_shm_global = 25;
      st_prio.wl_seat_id = 30;
      st_prio.wl_surfaces.insert(40);
      st_prio.wl_shell_surfaces.insert(41);
      st_prio.wl_shell_to_wl_surf[41] = 40;
      st_prio.reserved_ids = {101, 102, 103, 104};

      std::vector<uint8_t> prio_c2s;
      st_prio.try_bind_and_attach_all(prio_c2s);
      assert(st_prio.qt_surface_ext_id != 0 && st_prio.wp_viewporter_id != 0);
      assert(st_prio.wl_surf_to_ext.count(40) == 1 && st_prio.wl_surf_to_vp.count(40) == 1);
      assert(st_prio.wl_ddm_id == 0);  // deferred until more recycled IDs arrive!

      // 12b. expire_stale_lifecycle_guards clears expired skip_initial_commits (firing watchdog),
      //      disarms stale retain_cover_active (>1800ms), prunes older duplicate deferred IDs per
      //      named package while keeping its latest slot-pinning ID alive across >5.5s switches,
      //      and flushes anonymous `""` deferred destroys (>5500ms).
      auto t0 = std::chrono::steady_clock::now();
      st_prio.live_root_surf = 40;
      st_prio.skip_initial_commits = 2;
      st_prio.skip_commits_deadline = t0 - std::chrono::milliseconds(10);
      st_prio.retain_cover_active = true;
      st_prio.retain_cover_armed_at = t0 - std::chrono::milliseconds(2000);
      st_prio.deferred_destroy_by_pkg["org.pinned.pkg"] = {54u, 56u};
      st_prio.deferred_destroy_at[54u] = t0 - std::chrono::milliseconds(15000);
      st_prio.deferred_destroy_at[56u] = t0 - std::chrono::milliseconds(12000);
      st_prio.deferred_destroy_by_pkg[""].push_back(55u);
      st_prio.deferred_destroy_at[55u] = t0 - std::chrono::milliseconds(6000);

      bool skip_exp = false;
      auto gflush = st_prio.expire_stale_lifecycle_guards(t0, skip_exp);
      assert(skip_exp && st_prio.skip_initial_commits == 0);
      assert(!st_prio.retain_cover_active);
      assert(st_prio.deferred_destroy_by_pkg.count("") == 0);
      assert(st_prio.deferred_destroy_by_pkg["org.pinned.pkg"].size() == 1 &&
             st_prio.deferred_destroy_by_pkg["org.pinned.pkg"][0] == 56u);
      assert(gflush.size() == 16 && rd_u32(gflush.data()) == 55u &&
             rd_u32(gflush.data() + 8) == 54u);

      // 12c. End-to-end live socket `WaylandProxy::flush_deferred_destroy` regression test
      //      (guards `bridge_client` batch flush range-insert across queued packages!).
      auto up_sock = (std::filesystem::temp_directory_path() / "sd-ut-wlp-up.sock").string();
      auto dn_sock = (std::filesystem::temp_directory_path() / "sd-ut-wlp-dn.sock").string();
      ::unlink(up_sock.c_str());
      ::unlink(dn_sock.c_str());
      int ulfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
      assert(ulfd >= 0);
      struct sockaddr_un uad{};
      uad.sun_family = AF_UNIX;
      std::strncpy(uad.sun_path, up_sock.c_str(), sizeof(uad.sun_path) - 1);
      assert(::bind(ulfd, reinterpret_cast<struct sockaddr *>(&uad), sizeof(uad)) == 0);
      assert(::listen(ulfd, 4) == 0);

      WaylandProxy prx;
      assert(prx.start(dn_sock, up_sock, "test", ::getuid(), ::getgid(), true));
      prx.set_desktop_id("org.example.flush", "org.saildroid.app.pflush");

      int cfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
      struct sockaddr_un dad{};
      dad.sun_family = AF_UNIX;
      std::strncpy(dad.sun_path, dn_sock.c_str(), sizeof(dad.sun_path) - 1);
      assert(::connect(cfd, reinterpret_cast<struct sockaddr *>(&dad), sizeof(dad)) == 0);
      int sfd = ::accept(ulfd, nullptr, nullptr);
      assert(sfd >= 0);

      // Client creates wl_compositor(id=10)->create_surface(id=44), arms retain_cover, and sends
      // wl_surface.destroy(44), which defers destroy(44) under "org.example.flush".
      std::vector<uint8_t> init_s2c;
      auto g_comp = detail::build_wl_registry_bind_msg(2, 1, "wl_compositor", 4, 10);
      (void)g_comp;
      // Directly send wl_display.get_registry(1 -> 2), server announces wl_compositor(name=1,v=4) & qt_surface_extension(name=2,v=1)
      uint8_t get_reg[12];
      wr_u32(get_reg, 1u);
      wr_u32(get_reg + 4, (12u << 16) | 1u);
      wr_u32(get_reg + 8, 2u);
      assert(::send(cfd, get_reg, sizeof(get_reg), 0) == 12);
      uint8_t drain_buf[256];
      assert(::recv(sfd, drain_buf, sizeof(drain_buf), 0) > 0);

      auto ev_c = make_global_event(2, 1, "wl_compositor", 4);
      auto ev_sh = make_global_event(2, 2, "wl_shell", 1);
      std::vector<uint8_t> evs = ev_c;
      evs.insert(evs.end(), ev_sh.begin(), ev_sh.end());
      assert(::send(sfd, evs.data(), evs.size(), 0) == static_cast<ssize_t>(evs.size()));
      assert(::recv(cfd, drain_buf, sizeof(drain_buf), 0) > 0);
      assert(!prx.has_live_window());

      auto bind_c = detail::build_wl_registry_bind_msg(2, 1, "wl_compositor", 4, 10);
      auto bind_sh = detail::build_wl_registry_bind_msg(2, 2, "wl_shell", 1, 11);
      uint8_t create_s[12 + 16 + 8];
      wr_u32(create_s, 10u);
      wr_u32(create_s + 4, (12u << 16) | 0u);
      wr_u32(create_s + 8, 44u);
      wr_u32(create_s + 12, 11u);
      wr_u32(create_s + 16, (16u << 16) | 0u);
      wr_u32(create_s + 20, 45u);
      wr_u32(create_s + 24, 44u);
      wr_u32(create_s + 28, 45u);
      wr_u32(create_s + 32, (8u << 16) | 3u);  // wl_shell_surface.set_toplevel
      std::vector<uint8_t> req1 = bind_c;
      req1.insert(req1.end(), bind_sh.begin(), bind_sh.end());
      req1.insert(req1.end(), create_s, create_s + sizeof(create_s));
      assert(::send(cfd, req1.data(), req1.size(), 0) == static_cast<ssize_t>(req1.size()));
      assert(::recv(sfd, drain_buf, sizeof(drain_buf), 0) > 0);
      assert(prx.has_live_window());

      auto unmap_s = detail::build_wl_surface_attach_msg(44u, 0u, 0, 0);
      assert(::send(cfd, unmap_s.data(), unmap_s.size(), 0) == static_cast<ssize_t>(unmap_s.size()));
      assert(::recv(sfd, drain_buf, sizeof(drain_buf), 0) > 0);
      assert(!prx.has_live_window());

      // When guest cgroup is intentionally frozen, WaylandProxy auto-answers Lipstick's
      // wl_shell_surface.ping(45, 0x12345678) with wl_shell_surface.pong(45, 0x12345678)
      // without leaking stale pings to the frozen guest socket!
      prx.set_guest_frozen(true);
      ::usleep(10000);
      uint8_t ping_ev[12];
      wr_u32(ping_ev, 45u);
      wr_u32(ping_ev + 4, (12u << 16) | 0u);
      wr_u32(ping_ev + 8, 0x12345678u);
      assert(::send(sfd, ping_ev, sizeof(ping_ev), 0) == 12);
      uint8_t pong_req[12] = {};
      assert(::recv(sfd, pong_req, sizeof(pong_req), 0) == 12);
      assert(rd_u32(pong_req) == 45u && rd_u32(pong_req + 4) == ((12u << 16) | 0u) &&
             rd_u32(pong_req + 8) == 0x12345678u);
      prx.set_guest_frozen(false);

      // Now trigger flush_deferred_destroy across two queued packages (even if one has a surface
      // and one doesn't, testing `flush_req.insert` cleanly without throwing length_error!)
      prx.flush_deferred_destroy("org.example.flush");
      prx.flush_deferred_destroy("");
      ::usleep(30000);

      ::close(cfd);
      ::close(sfd);
      prx.shutdown();
      ::close(ulfd);
      ::unlink(up_sock.c_str());
      ::unlink(dn_sock.c_str());
    }
  }

  std::cout << "CONTAINER_WL_PROXY=PASS|xdg_rewrite=ok|wl_shell_multiwin=ok|focus_track=ok|"
               "live_cover_cfg=ok|visual_freeze=ok|qt_ext_raise=ok|wp_viewport_cover=ok|"
               "client_wp_vp=ok|vol_swallow=ok|clipboard=ok|back_gesture=ok|roundtrip_guard=ok|"
               "live_presented=ok|output_refresh_cap=ok|skip_stale_commits=ok|self_heal_guards=ok\n";
  return 0;
}
