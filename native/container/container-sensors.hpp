#pragma once
// Pure C++17 Sailfish OS sensorfw (com.nokia.SensorService) host bridge for
// high-API Android container slots (API 33 / API 35).
// Zero hardcoding, zero idle drain:
// - Dynamically discovers available sensor plugins from com.nokia.SensorService.
// - Activates/deactivates each SFOS hardware sensor strictly on demand when
//   Android's ISensors@1.0 HAL enables/disables it, and immediately releases
//   all sensors when the container enters screen-off freeze.
// - Converts SFOS sensorfw units to Android SensorEvent SI units (m/s^2, uT,
//   rad/s, degrees, lux, cm, unit quaternion).

#include "../host/third_party/json.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <map>
#include <mutex>
#include <poll.h>
#include <set>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#ifdef SAILDROID_ENABLE_MALIIT_GDBUS
#include <gio/gio.h>
#endif

namespace saildroid::csensors {

using Json = nlohmann::json;

// Standard Android SensorType values (hardware/interfaces/sensors/1.0/types.hal)
constexpr int32_t kSensorTypeAccel = 1;
constexpr int32_t kSensorTypeMag = 2;
constexpr int32_t kSensorTypeOrient = 3;
constexpr int32_t kSensorTypeGyro = 4;
constexpr int32_t kSensorTypeLight = 5;
constexpr int32_t kSensorTypeProx = 8;
constexpr int32_t kSensorTypeRotVec = 11;

constexpr int32_t kHandleAccel = 1;
constexpr int32_t kHandleMag = 2;
constexpr int32_t kHandleOrient = 3;
constexpr int32_t kHandleGyro = 4;
constexpr int32_t kHandleLight = 5;
constexpr int32_t kHandleProx = 6;
constexpr int32_t kHandleRotVec = 7;

struct SensorDescriptor {
  int32_t handle = 0;
  int32_t type = 0;
  std::string plugin;
  std::string dbus_iface;
  std::string dbus_prop;
  std::string name;
  std::string vendor = "Sailfish OS";
  std::string type_str;
  float max_range = 100.0f;
  float resolution = 0.01f;
  float power_ma = 0.25f;
  int32_t min_delay_us = 20000;
  int32_t max_delay_us = 1000000;
  uint32_t flags = 0;  // 0=continuous, 2=on-change, 3=wakeup+on-change
};

// Pure unit conversion helpers (covered by automated unit tests).
inline void convert_sfos_accel_to_android(double mx_mg, double my_mg, double mz_mg, float out[3]) {
  // SFOS sensorfw accelerometer reports milli-G; Android uses m/s^2.
  constexpr double kScale = 9.80665 / 1000.0;
  out[0] = static_cast<float>(mx_mg * kScale);
  out[1] = static_cast<float>(my_mg * kScale);
  out[2] = static_cast<float>(mz_mg * kScale);
}

inline void convert_sfos_mag_to_android(int32_t nx_nt, int32_t ny_nt, int32_t nz_nt, float out[3]) {
  // SFOS sensorfw magnetometer reports nanoTesla; Android uses microTesla.
  out[0] = static_cast<float>(nx_nt) / 1000.0f;
  out[1] = static_cast<float>(ny_nt) / 1000.0f;
  out[2] = static_cast<float>(nz_nt) / 1000.0f;
}

inline void convert_sfos_gyro_to_android(double dx_mdeg, double dy_mdeg, double dz_mdeg,
                                         float out[3]) {
  // SFOS sensorfw gyroscope reports millideg/s; Android uses rad/s.
  constexpr double kScale = 3.14159265358979323846 / 180000.0;
  out[0] = static_cast<float>(dx_mdeg * kScale);
  out[1] = static_cast<float>(dy_mdeg * kScale);
  out[2] = static_cast<float>(dz_mdeg * kScale);
}

inline void convert_sfos_euler_to_quaternion(double rx_deg, double ry_deg, double rz_deg,
                                             float out[4]) {
  constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
  double hx = rx_deg * kDegToRad * 0.5;
  double hy = ry_deg * kDegToRad * 0.5;
  double hz = rz_deg * kDegToRad * 0.5;
  double cx = std::cos(hx), sx = std::sin(hx);
  double cy = std::cos(hy), sy = std::sin(hy);
  double cz = std::cos(hz), sz = std::sin(hz);
  double qx = sx * cy * cz - cx * sy * sz;
  double qy = cx * sy * cz + sx * cy * sz;
  double qz = cx * cy * sz - sx * sy * cz;
  double qw = cx * cy * cz + sx * sy * sz;
  double norm = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
  if (norm > 1e-6) {
    qx /= norm;
    qy /= norm;
    qz /= norm;
    qw /= norm;
  } else {
    qx = qy = qz = 0.0;
    qw = 1.0;
  }
  out[0] = static_cast<float>(qx);
  out[1] = static_cast<float>(qy);
  out[2] = static_cast<float>(qz);
  out[3] = static_cast<float>(qw);
}

inline std::vector<SensorDescriptor> build_sensor_catalog_from_plugins(
    const std::set<std::string> &plugins) {
  std::vector<SensorDescriptor> out;
  if (plugins.count("accelerometersensor")) {
    out.push_back({kHandleAccel, kSensorTypeAccel, "accelerometersensor",
                   "local.AccelerometerSensor", "xyz", "SailDroid Accelerometer", "Sailfish OS",
                   "android.sensor.accelerometer", 78.4532f, 0.001f, 0.25f, 20000, 1000000, 0});
  }
  if (plugins.count("magnetometersensor")) {
    out.push_back({kHandleMag, kSensorTypeMag, "magnetometersensor", "local.MagnetometerSensor",
                   "magneticField", "SailDroid Magnetometer", "Sailfish OS",
                   "android.sensor.magnetic_field", 4912.0f, 0.01f, 0.5f, 20000, 1000000, 0});
  }
  if (plugins.count("compasssensor")) {
    out.push_back({kHandleOrient, kSensorTypeOrient, "compasssensor", "local.CompassSensor",
                   "value", "SailDroid Orientation", "Sailfish OS", "android.sensor.orientation",
                   360.0f, 0.1f, 0.5f, 20000, 1000000, 0});
  }
  if (plugins.count("gyroscopesensor")) {
    out.push_back({kHandleGyro, kSensorTypeGyro, "gyroscopesensor", "local.GyroscopeSensor",
                   "value", "SailDroid Gyroscope", "Sailfish OS", "android.sensor.gyroscope",
                   34.9066f, 0.001f, 0.5f, 20000, 1000000, 0});
  }
  if (plugins.count("alssensor")) {
    out.push_back({kHandleLight, kSensorTypeLight, "alssensor", "local.ALSSensor", "lux",
                   "SailDroid Ambient Light", "Sailfish OS", "android.sensor.light", 40000.0f, 1.0f,
                   0.1f, 0, 0, 2});
  }
  if (plugins.count("proximitysensor")) {
    out.push_back({kHandleProx, kSensorTypeProx, "proximitysensor", "local.ProximitySensor",
                   "proximity", "SailDroid Proximity", "Sailfish OS", "android.sensor.proximity",
                   5.0f, 5.0f, 0.1f, 0, 0, 3});
  }
  if (plugins.count("rotationsensor")) {
    out.push_back({kHandleRotVec, kSensorTypeRotVec, "rotationsensor", "local.RotationSensor",
                   "rotation", "SailDroid Rotation Vector", "Sailfish OS",
                   "android.sensor.rotation_vector", 1.0f, 0.0001f, 0.6f, 20000, 1000000, 0});
  }
  return out;
}

inline int64_t boottime_ns() {
  struct timespec ts{};
#ifdef CLOCK_BOOTTIME
  ::clock_gettime(CLOCK_BOOTTIME, &ts);
#else
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

class ContainerSensorBridge {
 public:
  bool start(const std::string &sock_path) {
    shutdown();
    sock_path_ = sock_path;
    stop_.store(false);
    paused_.store(false);

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(sock_path).parent_path(), ec);
    ::unlink(sock_path.c_str());

    lfd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lfd_ < 0) return false;
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
    if (::bind(lfd_, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0 ||
        ::chmod(sock_path.c_str(), 0666) != 0 || ::listen(lfd_, 4) != 0) {
      ::close(lfd_);
      lfd_ = -1;
      ::unlink(sock_path.c_str());
      return false;
    }

    discover_sensors();
    accept_thread_ = std::thread([this]() { run_accept_loop(); });
    poll_thread_ = std::thread([this]() { run_poll_loop(); });
    return true;
  }

  void set_paused(bool paused) {
    bool prev = paused_.exchange(paused);
    if (prev != paused) {
      cv_.notify_all();
    }
  }

  Json status_json() {
    std::lock_guard<std::mutex> lk(mu_);
    int act_hw = 0;
    int req_guest = 0;
    for (const auto &[_, st] : states_) {
      if (st.sfos_sid >= 0) ++act_hw;
      if (st.enabled) ++req_guest;
    }
    return Json{{"available_count", static_cast<int>(catalog_.size())},
                {"active_count", act_hw},
                {"guest_requested_count", req_guest},
                {"hal_connected", client_fd_ >= 0},
                {"paused", paused_.load()}};
  }

  void shutdown() {
    stop_.store(true);
    cv_.notify_all();
    if (lfd_ >= 0) {
      ::shutdown(lfd_, SHUT_RDWR);
    }
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (client_fd_ >= 0) {
        ::shutdown(client_fd_, SHUT_RDWR);
        ::close(client_fd_);
        client_fd_ = -1;
      }
    }
    if (accept_thread_.joinable()) accept_thread_.join();
    if (poll_thread_.joinable()) poll_thread_.join();
    release_all_sfos_sessions();
    if (lfd_ >= 0) {
      ::close(lfd_);
      lfd_ = -1;
    }
    if (!sock_path_.empty()) {
      ::unlink(sock_path_.c_str());
      sock_path_.clear();
    }
  }

  ~ContainerSensorBridge() { shutdown(); }

 private:
  struct ActiveState {
    bool enabled = false;
    int period_ms = 50;
    int32_t sfos_sid = -1;
    int sock_fd = -1;
    int64_t next_sample_ms = 0;
    bool has_last_scalar = false;
    float last_scalar = -9999.0f;
  };

  void discover_sensors() {
    std::set<std::string> plugins;
#ifdef SAILDROID_ENABLE_MALIIT_GDBUS
    GError *err = nullptr;
    GDBusConnection *sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
    if (sys) {
      GVariant *res = g_dbus_connection_call_sync(
          sys, "com.nokia.SensorService", "/SensorManager", "local.SensorManager",
          "availableSensorPlugins", nullptr, G_VARIANT_TYPE("(as)"),
          G_DBUS_CALL_FLAGS_NO_AUTO_START, 1200, nullptr, &err);
      if (res) {
        GVariantIter *it = nullptr;
        g_variant_get(res, "(as)", &it);
        const gchar *name = nullptr;
        while (it && g_variant_iter_loop(it, "&s", &name)) {
          if (name && *name) plugins.insert(name);
        }
        if (it) g_variant_iter_free(it);
        g_variant_unref(res);
      } else if (err) {
        g_error_free(err);
      }
      g_object_unref(sys);
    } else if (err) {
      g_error_free(err);
    }
#endif
    std::lock_guard<std::mutex> lk(mu_);
    catalog_ = build_sensor_catalog_from_plugins(plugins);
    states_.clear();
    for (const auto &d : catalog_) {
      states_[d.handle] = ActiveState{};
    }
    std::cerr << "SAILDROID_SENSORS=discovered|count=" << catalog_.size() << "\n";
  }

  void send_json_locked(const Json &j) {
    if (client_fd_ < 0) return;
    std::string line = j.dump() + "\n";
    size_t off = 0;
    while (off < line.size()) {
      ssize_t n = ::send(client_fd_, line.data() + off, line.size() - off, MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) {
        ::close(client_fd_);
        client_fd_ = -1;
        break;
      }
      off += static_cast<size_t>(n);
    }
  }

  void send_catalog_locked() {
    Json arr = Json::array();
    for (const auto &d : catalog_) {
      arr.push_back({{"handle", d.handle},
                     {"type", d.type},
                     {"name", d.name},
                     {"vendor", d.vendor},
                     {"type_str", d.type_str},
                     {"max_range", d.max_range},
                     {"resolution", d.resolution},
                     {"power", d.power_ma},
                     {"min_delay", d.min_delay_us},
                     {"max_delay", d.max_delay_us},
                     {"flags", d.flags}});
    }
    send_json_locked({{"op", "list"}, {"sensors", arr}});
  }

  static int min_poll_period_ms_for_handle(int32_t handle) {
    if (handle == kHandleLight || handle == kHandleProx) return 500;
    if (handle == kHandleMag || handle == kHandleOrient) return 100;
    return 60;  // ~16.7 Hz for accel/gyro/rotvec: smooth UX with 5x lower D-Bus CPU
  }

  void run_accept_loop() {
    while (!stop_.load()) {
      struct pollfd pfd{lfd_, POLLIN, 0};
      int pr = ::poll(&pfd, 1, -1);
      if (pr <= 0 || !(pfd.revents & POLLIN) || stop_.load()) continue;
      int cfd = ::accept4(lfd_, nullptr, nullptr, SOCK_CLOEXEC);
      if (cfd < 0) continue;
      {
        std::lock_guard<std::mutex> lk(mu_);
        if (client_fd_ >= 0) ::close(client_fd_);
        client_fd_ = cfd;
        send_catalog_locked();
      }
      std::string buf;
      char tmp[4096];
      while (!stop_.load()) {
        struct pollfd cp{cfd, POLLIN, 0};
        int cr = ::poll(&cp, 1, -1);
        if (cr < 0) {
          if (errno == EINTR) continue;
          break;
        }
        if (cr == 0 || stop_.load()) break;
        ssize_t n = ::read(cfd, tmp, sizeof(tmp));
        if (n <= 0) break;
        buf.append(tmp, static_cast<size_t>(n));
        size_t nl = 0;
        while ((nl = buf.find('\n')) != std::string::npos) {
          std::string line = buf.substr(0, nl);
          buf.erase(0, nl + 1);
          if (line.empty()) continue;
          try {
            Json req = Json::parse(line);
            std::string op = req.value("op", "");
            if (op == "activate") {
              int32_t h = req.value("handle", 0);
              bool en = req.value("enabled", false);
              {
                std::lock_guard<std::mutex> lk(mu_);
                auto it = states_.find(h);
                if (it != states_.end()) {
                  it->second.enabled = en;
                  it->second.next_sample_ms = 0;
                  it->second.has_last_scalar = false;
                }
              }
              cv_.notify_all();
            } else if (op == "batch") {
              int32_t h = req.value("handle", 0);
              int floor_ms = min_poll_period_ms_for_handle(h);
              int pms = std::clamp(req.value("period_ms", floor_ms), floor_ms, 1000);
              {
                std::lock_guard<std::mutex> lk(mu_);
                auto it = states_.find(h);
                if (it != states_.end()) it->second.period_ms = pms;
              }
              cv_.notify_all();
            } else if (op == "list") {
              std::lock_guard<std::mutex> lk(mu_);
              send_catalog_locked();
            }
          } catch (...) {
          }
        }
      }
      {
        std::lock_guard<std::mutex> lk(mu_);
        if (client_fd_ == cfd) {
          ::close(cfd);
          client_fd_ = -1;
        }
        for (auto &[_, st] : states_) st.enabled = false;
      }
      cv_.notify_all();
    }
  }

  void release_all_sfos_sessions() {
#ifdef SAILDROID_ENABLE_MALIIT_GDBUS
    GError *err = nullptr;
    GDBusConnection *sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
    if (err) g_error_free(err);
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto &d : catalog_) {
      auto &st = states_[d.handle];
      if (st.sock_fd >= 0) {
        ::close(st.sock_fd);
        st.sock_fd = -1;
      }
      if (st.sfos_sid >= 0) {
        if (sys) stop_sfos_sensor(sys, d, st.sfos_sid);
        st.sfos_sid = -1;
      }
    }
    if (sys) g_object_unref(sys);
#endif
  }

#ifdef SAILDROID_ENABLE_MALIIT_GDBUS
  static int connect_sensord_session_socket(int32_t sid) {
    if (sid < 0) return -1;
    for (const char *sp : {"/run/sensord.sock", "/var/run/sensord.sock"}) {
      int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
      if (fd < 0) continue;
      struct sockaddr_un addr{};
      addr.sun_family = AF_UNIX;
      std::strncpy(addr.sun_path, sp, sizeof(addr.sun_path) - 1);
      if (::connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        continue;
      }
      struct timeval tv{0, 400000};
      (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
      (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
      if (::send(fd, &sid, sizeof(sid), MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof(sid))) {
        ::close(fd);
        return -1;
      }
      uint8_t ack = 0;
      if (::recv(fd, &ack, 1, 0) != 1) {
        ::close(fd);
        return -1;
      }
      int fl = ::fcntl(fd, F_GETFL, 0);
      if (fl >= 0) (void)::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
      return fd;
    }
    return -1;
  }

  static void drain_sensord_socket(int fd) {
    if (fd < 0) return;
    char discard[4096];
    while (::recv(fd, discard, sizeof(discard), MSG_DONTWAIT) > 0) {}
  }

  static int32_t start_sfos_sensor(GDBusConnection *sys, const SensorDescriptor &d, int period_ms,
                                   int &sock_fd_out) {
    sock_fd_out = -1;
    GError *err = nullptr;
    GVariant *lr = g_dbus_connection_call_sync(
        sys, "com.nokia.SensorService", "/SensorManager", "local.SensorManager", "loadPlugin",
        g_variant_new("(s)", d.plugin.c_str()), G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE,
        800, nullptr, &err);
    if (lr) g_variant_unref(lr);
    if (err) {
      g_error_free(err);
      err = nullptr;
    }
    gint64 mypid = static_cast<gint64>(::getpid());
    GVariant *rr = g_dbus_connection_call_sync(
        sys, "com.nokia.SensorService", "/SensorManager", "local.SensorManager", "requestSensor",
        g_variant_new("(sx)", d.plugin.c_str(), mypid), G_VARIANT_TYPE("(i)"),
        G_DBUS_CALL_FLAGS_NONE, 800, nullptr, &err);
    if (!rr) {
      if (err) g_error_free(err);
      return -1;
    }
    gint32 sid = -1;
    g_variant_get(rr, "(i)", &sid);
    g_variant_unref(rr);
    if (sid < 0) return -1;

    // Establish and acknowledge /run/sensord.sock data channel for `sid` BEFORE starting the
    // sensor so sensorfwd's SocketHandler never fails writes or drops the session after 8s!
    sock_fd_out = connect_sensord_session_socket(sid);

    std::string path = "/SensorManager/" + d.plugin;
    int clamped_ms = std::clamp(period_ms, 20, 1000);
    GVariant *ir = g_dbus_connection_call_sync(
        sys, "com.nokia.SensorService", path.c_str(), d.dbus_iface.c_str(), "setInterval",
        g_variant_new("(ii)", sid, clamped_ms), nullptr, G_DBUS_CALL_FLAGS_NONE, 600, nullptr, &err);
    if (ir) g_variant_unref(ir);
    if (err) {
      g_error_free(err);
      err = nullptr;
    }

    GVariant *sr = g_dbus_connection_call_sync(
        sys, "com.nokia.SensorService", path.c_str(), d.dbus_iface.c_str(), "start",
        g_variant_new("(i)", sid), nullptr, G_DBUS_CALL_FLAGS_NONE, 800, nullptr, &err);
    if (sr) g_variant_unref(sr);
    if (err) g_error_free(err);
    return sid;
  }

  static void stop_sfos_sensor(GDBusConnection *sys, const SensorDescriptor &d, int32_t sid) {
    if (!sys || sid < 0) return;
    GError *err = nullptr;
    std::string path = "/SensorManager/" + d.plugin;
    GVariant *sr = g_dbus_connection_call_sync(
        sys, "com.nokia.SensorService", path.c_str(), d.dbus_iface.c_str(), "stop",
        g_variant_new("(i)", sid), nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START, 600, nullptr, &err);
    if (sr) g_variant_unref(sr);
    if (err) {
      g_error_free(err);
      err = nullptr;
    }
    gint64 mypid = static_cast<gint64>(::getpid());
    GVariant *rr = g_dbus_connection_call_sync(
        sys, "com.nokia.SensorService", "/SensorManager", "local.SensorManager", "releaseSensor",
        g_variant_new("(six)", d.plugin.c_str(), sid, mypid), nullptr,
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 600, nullptr, &err);
    if (rr) g_variant_unref(rr);
    if (err) g_error_free(err);
  }

  static bool sample_sfos_sensor(GDBusConnection *sys, const SensorDescriptor &d, float out[4],
                                 int &out_cnt) {
    out_cnt = 0;
    GError *err = nullptr;
    std::string path = "/SensorManager/" + d.plugin;
    GVariant *res = g_dbus_connection_call_sync(
        sys, "com.nokia.SensorService", path.c_str(), "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", d.dbus_iface.c_str(), d.dbus_prop.c_str()), G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, nullptr, &err);
    if (!res) {
      if (err) g_error_free(err);
      return false;
    }
    GVariant *v = nullptr;
    g_variant_get(res, "(v)", &v);
    g_variant_unref(res);
    if (!v) return false;

    bool ok = false;
    if (d.handle == kHandleAccel && g_variant_is_of_type(v, G_VARIANT_TYPE("(tddd)"))) {
      guint64 ts = 0;
      gdouble x = 0, y = 0, z = 0;
      g_variant_get(v, "(tddd)", &ts, &x, &y, &z);
      if (ts > 0) {
        convert_sfos_accel_to_android(x, y, z, out);
        out_cnt = 3;
        ok = true;
      }
    } else if (d.handle == kHandleGyro && g_variant_is_of_type(v, G_VARIANT_TYPE("(tddd)"))) {
      guint64 ts = 0;
      gdouble x = 0, y = 0, z = 0;
      g_variant_get(v, "(tddd)", &ts, &x, &y, &z);
      if (ts > 0) {
        convert_sfos_gyro_to_android(x, y, z, out);
        out_cnt = 3;
        ok = true;
      }
    } else if (d.handle == kHandleMag && g_variant_is_of_type(v, G_VARIANT_TYPE("(tiiiiiii)"))) {
      guint64 ts = 0;
      gint32 lvl = 0, x = 0, y = 0, z = 0, rx = 0, ry = 0, rz = 0;
      g_variant_get(v, "(tiiiiiii)", &ts, &lvl, &x, &y, &z, &rx, &ry, &rz);
      if (ts > 0) {
        convert_sfos_mag_to_android(x, y, z, out);
        out_cnt = 3;
        ok = true;
      }
    } else if (d.handle == kHandleOrient && g_variant_is_of_type(v, G_VARIANT_TYPE("(tiiii)"))) {
      guint64 ts = 0;
      gint32 deg = 0, raw = 0, corr = 0, lvl = 0;
      g_variant_get(v, "(tiiii)", &ts, &deg, &raw, &corr, &lvl);
      if (ts > 0) {
        out[0] = static_cast<float>(deg);
        out[1] = 0.0f;
        out[2] = 0.0f;
        out_cnt = 3;
        ok = true;
      }
    } else if (d.handle == kHandleRotVec && g_variant_is_of_type(v, G_VARIANT_TYPE("(tddd)"))) {
      guint64 ts = 0;
      gdouble rx = 0, ry = 0, rz = 0;
      g_variant_get(v, "(tddd)", &ts, &rx, &ry, &rz);
      if (ts > 0) {
        convert_sfos_euler_to_quaternion(rx, ry, rz, out);
        out_cnt = 4;
        ok = true;
      }
    } else if (d.handle == kHandleLight && g_variant_is_of_type(v, G_VARIANT_TYPE("(tu)"))) {
      guint64 ts = 0;
      guint32 lux = 0;
      g_variant_get(v, "(tu)", &ts, &lux);
      out[0] = static_cast<float>(lux);
      out_cnt = 1;
      ok = true;
    } else if (d.handle == kHandleProx && g_variant_is_of_type(v, G_VARIANT_TYPE("(tu)"))) {
      guint64 ts = 0;
      guint32 dist = 5;
      g_variant_get(v, "(tu)", &ts, &dist);
      out[0] = (dist == 0) ? 0.0f : 5.0f;
      out_cnt = 1;
      ok = true;
    }
    g_variant_unref(v);
    return ok;
  }
#endif

  void run_poll_loop() {
#ifdef SAILDROID_ENABLE_MALIIT_GDBUS
    GError *err = nullptr;
    GDBusConnection *sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
    if (err) g_error_free(err);
    if (!sys) return;

    while (!stop_.load()) {
      int wait_ms = -1;
      std::vector< std::pair<SensorDescriptor, int> > to_start;
      std::vector<std::tuple<SensorDescriptor, int32_t, int>> to_stop;
      std::vector<std::pair<SensorDescriptor, int>> to_sample;

      int64_t now_ms = boottime_ns() / 1000000LL;
      {
        std::unique_lock<std::mutex> lk(mu_);
        bool is_paused = paused_.load() || client_fd_ < 0;
        for (const auto &d : catalog_) {
          auto &st = states_[d.handle];
          bool want = st.enabled && !is_paused;
          if (want && st.sfos_sid < 0) {
            int eff_p = std::max(st.period_ms, min_poll_period_ms_for_handle(d.handle));
            to_start.emplace_back(d, eff_p);
          } else if (!want && st.sfos_sid >= 0) {
            to_stop.emplace_back(d, st.sfos_sid, st.sock_fd);
            st.sfos_sid = -1;
            st.sock_fd = -1;
          } else if (want && st.sfos_sid >= 0) {
            drain_sensord_socket(st.sock_fd);
            if (now_ms >= st.next_sample_ms) {
              to_sample.emplace_back(d, st.sock_fd);
              int eff_period = std::max(st.period_ms, min_poll_period_ms_for_handle(d.handle));
              st.next_sample_ms = now_ms + eff_period;
            }
            int rem = static_cast<int>(std::max<int64_t>(20, st.next_sample_ms - now_ms));
            wait_ms = (wait_ms < 0) ? rem : std::min(wait_ms, rem);
          }
        }
        if (to_start.empty() && to_stop.empty() && to_sample.empty()) {
          if (wait_ms < 0) {
            // TRUE ZERO WAKEUPS when no sensors are enabled or container is frozen!
            cv_.wait(lk, [this]() {
              if (stop_.load()) return true;
              if (paused_.load() || client_fd_ < 0) {
                for (const auto &[_, s] : states_) {
                  if (s.sfos_sid >= 0) return true;
                }
                return false;
              }
              for (const auto &[_, s] : states_) {
                if (s.enabled) return true;
              }
              return false;
            });
          } else {
            cv_.wait_for(lk, std::chrono::milliseconds(wait_ms));
          }
          continue;
        }
      }

      for (const auto &[d, sid, sfd] : to_stop) {
        if (sfd >= 0) ::close(sfd);
        stop_sfos_sensor(sys, d, sid);
      }
      for (const auto &[d, eff_p] : to_start) {
        int sfd = -1;
        int32_t sid = start_sfos_sensor(sys, d, eff_p, sfd);
        if (sid >= 0) {
          std::lock_guard<std::mutex> lk(mu_);
          if (states_[d.handle].sock_fd >= 0) ::close(states_[d.handle].sock_fd);
          states_[d.handle].sfos_sid = sid;
          states_[d.handle].sock_fd = sfd;
          states_[d.handle].next_sample_ms = boottime_ns() / 1000000LL + 30;
        } else if (sfd >= 0) {
          ::close(sfd);
        }
      }
      for (const auto &[d, sfd] : to_sample) {
        drain_sensord_socket(sfd);
        float vals[4] = {0, 0, 0, 0};
        int cnt = 0;
        if (!sample_sfos_sensor(sys, d, vals, cnt) || cnt <= 0) continue;
        std::lock_guard<std::mutex> lk(mu_);
        auto &st = states_[d.handle];
        // On-change sensors (Light / Proximity): emit only on first sample or value change
        if (d.flags >= 2) {
          if (st.has_last_scalar && std::fabs(st.last_scalar - vals[0]) < 0.01f) continue;
          st.has_last_scalar = true;
          st.last_scalar = vals[0];
        }
        Json jv = Json::array();
        for (int i = 0; i < cnt; ++i) jv.push_back(vals[i]);
        send_json_locked({{"op", "event"},
                          {"handle", d.handle},
                          {"type", d.type},
                          {"ts", boottime_ns()},
                          {"v", jv}});
      }
    }
    g_object_unref(sys);
#endif
  }

  std::string sock_path_;
  int lfd_ = -1;
  int client_fd_ = -1;
  std::atomic<bool> stop_{false};
  std::atomic<bool> paused_{false};
  std::mutex mu_;
  std::condition_variable cv_;
  std::vector<SensorDescriptor> catalog_;
  std::map<int32_t, ActiveState> states_;
  std::thread accept_thread_;
  std::thread poll_thread_;
};

}  // namespace saildroid::csensors
