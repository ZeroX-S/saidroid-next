// Unit test for SFOS sensorfw unit conversions, dynamic plugin catalog discovery,
// and ContainerLocationHub nav-exemption / low-power filtering.
#include "../container-location.hpp"
#include "../container-sensors.hpp"
#include <atomic>
#include <cassert>
#include <cmath>
#include <iostream>
#include <sys/socket.h>
#include <sys/un.h>

int main() {
  using namespace saildroid::csensors;
  using namespace saildroid::cloc;

  // 1. Accelerometer milli-G -> m/s^2
  float acc[3] = {};
  convert_sfos_accel_to_android(-13.9, -15.6, 1000.0, acc);
  assert(std::fabs(acc[2] - 9.80665f) < 0.01f);
  assert(acc[0] < 0.0f && acc[1] < 0.0f);

  // 2. Magnetometer nT -> uT
  float mag[3] = {};
  convert_sfos_mag_to_android(-103280, -13929, -25697, mag);
  assert(std::fabs(mag[0] - (-103.28f)) < 0.01f);
  assert(std::fabs(mag[1] - (-13.929f)) < 0.01f);

  // 3. Gyroscope mdeg/s -> rad/s (180,000 mdeg/s = pi rad/s)
  float gyro[3] = {};
  convert_sfos_gyro_to_android(180000.0, 0.0, -90000.0, gyro);
  assert(std::fabs(gyro[0] - 3.1415926f) < 0.001f);
  assert(std::fabs(gyro[2] - (-1.5707963f)) < 0.001f);

  // 4. Rotation vector SFOS MeeGo Euler (flat face-up ry=180, compass=141 -> rz=39) -> ENU quaternion
  float q[4] = {};
  convert_sfos_euler_to_quaternion(2.0, 180.0, 39.0, q);
  float norm = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
  assert(std::fabs(norm - 1.0f) < 0.001f);
  // Flat face-up with 141 deg heading must have near-zero qx/qy and qz ≈ -0.942, qw ≈ +0.334
  assert(std::fabs(q[0]) < 0.05f && std::fabs(q[1]) < 0.05f);
  assert(std::fabs(q[2] - (-0.9425f)) < 0.02f && std::fabs(q[3] - 0.3338f) < 0.02f);

  // 4b. Pressure Pa -> hPa & SFOS PoseData -> Android Surface.ROTATION_0..270
  assert(std::fabs(convert_sfos_pressure_pa_to_hpa(101325) - 1013.25f) < 0.01f);
  int rot = -1;
  assert(map_sfos_pose_to_android_device_orientation(2, rot) && rot == 0);
  assert(map_sfos_pose_to_android_device_orientation(4, rot) && rot == 1);
  assert(map_sfos_pose_to_android_device_orientation(1, rot) && rot == 2);
  assert(map_sfos_pose_to_android_device_orientation(3, rot) && rot == 3);
  assert(!map_sfos_pose_to_android_device_orientation(6, rot));

  // 5. Dynamic catalog discovery:
  // Full 9-axis IMU + ALS + Proximity + StepCounter + Orientation + Barometer:
  // compasssensor & rotationsensor must NOT shadow AOSP native 9-axis Kalman SensorFusion,
  // while stepcountersensor exposes both STEP_COUNTER (19) and STEP_DETECTOR (18).
  auto cat = build_sensor_catalog_from_plugins(
      {"accelerometersensor", "magnetometersensor", "gyroscopesensor", "compasssensor",
       "rotationsensor", "alssensor", "proximitysensor", "stepcountersensor",
       "orientationsensor", "pressuresensor"});
  assert(cat.size() == 9);
  bool saw_step_cnt = false, saw_step_det = false, saw_baro = false, saw_dev_ori = false;
  for (const auto &d : cat) {
    assert(d.type != kSensorTypeOrient && d.type != kSensorTypeRotVec);
    if (d.type == kSensorTypeStepCounter) saw_step_cnt = true;
    if (d.type == kSensorTypeStepDetector) saw_step_det = true;
    if (d.type == kSensorTypePressure) saw_baro = true;
    if (d.type == kSensorTypeDeviceOrient) saw_dev_ori = true;
  }
  assert(saw_step_cnt && saw_step_det && saw_baro && saw_dev_ori);

  // Gyro-less device fallback: compasssensor & rotationsensor ARE exposed when gyro is absent.
  auto fallback_cat = build_sensor_catalog_from_plugins(
      {"accelerometersensor", "magnetometersensor", "compasssensor", "rotationsensor"});
  assert(fallback_cat.size() == 4);

  auto empty_cat = build_sensor_catalog_from_plugins({});
  assert(empty_cat.empty());

  // 6. LocationFix validation & low-power vs fine navigation hub refcounting
  LocationFix bad0;
  assert(!is_valid_fix(bad0));
  LocationFix badnan;
  badnan.lat = std::nan("");
  badnan.lon = 10.0;
  assert(!is_valid_fix(badnan));
  LocationFix okf;
  okf.lat = 10.0;
  okf.lon = 20.0;
  assert(is_valid_fix(okf));

  std::string sock = "/tmp/sd-test-loc-" + std::to_string(::getpid()) + ".sock";
  std::atomic<int> geo_active{0};
  std::atomic<uint32_t> nav_cnt{0};
  ContainerLocationHub hub;
  hub.cache_path = "/tmp/sd-test-loc-cache-" + std::to_string(::getpid()) + ".json";
  assert(hub.start(
      sock,
      [&](bool act, uint32_t, bool) { geo_active.store(act ? 1 : 0); },
      [&](uint32_t n) { nav_cnt.store(n); }));

  int cfd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  assert(cfd >= 0);
  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, sock.c_str(), sizeof(addr.sun_path) - 1);
  assert(::connect(cfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0);

  // 24-hour background listener (e.g. TwilightService) must NOT trigger active GPS or nav exemption
  const char *lp_req =
      "{\"op\":\"start\",\"role\":\"network\",\"fine\":false,\"interval_ms\":86400000}\n";
  assert(::send(cfd, lp_req, std::strlen(lp_req), 0) > 0);
  ::usleep(120000);
  assert(geo_active.load() == 0);
  assert(nav_cnt.load() == 0);

  // Fine 1s navigation request MUST activate Geoclue and nav anti-freeze exemption
  const char *nav_req =
      "{\"op\":\"start\",\"role\":\"gnss\",\"fine\":true,\"allow_cached\":false,\"interval_ms\":1000}\n";
  assert(::send(cfd, nav_req, std::strlen(nav_req), 0) > 0);
  ::usleep(120000);
  assert(geo_active.load() == 1);
  assert(nav_cnt.load() == 1);

  // Stopping must immediately release Geoclue and nav exemption (zero idle drain)
  const char *stop_req = "{\"op\":\"stop\"}\n";
  assert(::send(cfd, stop_req, std::strlen(stop_req), 0) > 0);
  ::usleep(120000);
  assert(geo_active.load() == 0);
  assert(nav_cnt.load() == 0);

  ::close(cfd);
  hub.shutdown();
  ::unlink(hub.cache_path.c_str());

  std::cout
      << "CONTAINER_SENSORS_BRIDGE=PASS|accel=ok|mag=ok|gyro=ok|quat=ok|catalog=ok|loc_hub=ok\n";
  return 0;
}
