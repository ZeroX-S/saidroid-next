#define main broker_main
#include "../saildroid-binder-broker.c"
#undef main
#include <assert.h>
#include <math.h>

static unsigned calls;
static void *capture_call(const char *service, const char *path, const char *iface, const char *method) {
    const struct host_sensor *s = &g_host_sensors[accel_slot];
    assert(service && path && iface && s->session_id == 42);
    assert(calls < 2 && !strcmp(method, calls++ ? "releaseSensor" : "stop"));
    assert(fcntl(s->sock_fd, F_GETFD) >= 0);
    struct epoll_event event;
    assert(epoll_wait(g_epoll_fd, &event, 1, 0) == 0);
    return NULL; /* exercise both calls even when the bus returns no reply */
}

static void check_shutdown(void) {
    g_dbus.tried = g_dbus.ok = true;
    g_dbus.msg_new_call = capture_call;
    g_epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    struct host_sensor *s = &g_host_sensors[accel_slot];
    for (int i = 0; i < 4; ++i) {
        int pair[2];
        assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        s->session_id = 42;
        s->sock_fd = pair[0];
        struct epoll_event event = {.events = EPOLLIN};
        assert(!epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, pair[0], &event));
        calls = 0;
        if (i % 2) {
            close(pair[1]);
            handle_sensor_socket_event(accel_slot);
        } else {
            assert(write(pair[1], "a", 1) == 1);
            assert(epoll_wait(g_epoll_fd, &event, 1, 0) == 1);
            sfw_stop_stream(accel_slot);
            close(pair[1]);
        }
        sfw_stop_stream(accel_slot);
        assert(s->session_id == -1 && s->sock_fd == -1 && calls == (i % 2 ? 0u : 2u));
        assert(fcntl(pair[0], F_GETFD) < 0 && errno == EBADF);
    }
    close(g_epoll_fd);
    g_epoll_fd = -1;
    puts("SENSOR_SHUTDOWN=PASS|disarm-stop-release-close=2|peer_eof=2");
}

/* Build with cc -O2 test-compass.c -lm -ldl */
int main(void) {
    sfw_add_sensor("accelerometersensor");
    sfw_add_sensor("compasssensor");
    sfw_add_gravity();
    sfw_add_rotation_vector();
    assert(gravity_slot == 2 && vector_slot == 3);
    for (const char **p = (const char *[]){"magnetometersensor", "gyroscopesensor", "alssensor",
                                           "pressuresensor", "proximitysensor", NULL}; *p; ++p)
        sfw_add_sensor(*p);
    const char *names[] = {"Accelerometer Sensor", "Orientation Sensor", "Gravity Sensor",
                           "Rotation Vector Sensor", "Magnetometer Sensor", "Gyroscope Sensor",
                           "Light Sensor", "Pressure Sensor", "Proximity Sensor"};
    assert(g_host_sensor_count == sizeof(names) / sizeof(*names));
    for (size_t i = 0; i < g_host_sensor_count; ++i) {
        struct parcel_out reply = {0};
        assert(pout_write_flattened_sensor(&reply, &g_host_sensors[i]));
        uint32_t n;
        memcpy(&n, reply.data + 4, 4);
        assert(n == strlen(names[i]) && !memcmp(reply.data + 8, names[i], n));
        size_t off = 8 + ((n + 3) & ~3U);
        memcpy(&n, reply.data + off, 4);
        assert(n == 7 && !memcmp(reply.data + off + 4, "Android", n));
    }
    puts("SENSOR_PARCELS=PASS|native=9|vendor=Android");
    check_shutdown();
    angle2 = atan2f;
    rootf = sqrtf;
    sine = sinf;
    cosine = cosf;
    int fd[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, fd) == 0);
    struct sensor_conn conn = {
        .send_fd = fd[0], .enabled_mask = (1U << compass_slot) | (1U << vector_slot) | (1U << gravity_slot)
    };
    g_sensor_conns = &conn;
    g_sensor_conn_count = 1;
    uint8_t rec[24] = {0};
    float accel[] = {0, 0, 1000};
    memcpy(rec + 8, accel, sizeof(accel));
    sfw_decode_and_broadcast(accel_slot, rec);
    struct sd_asensor_event ge;
    assert(recv(fd[1], &ge, sizeof(ge), 0) == sizeof(ge));
    assert(ge.sensor == 9 && ge.type == 9 && fabsf(ge.u.vec.z - 9.80665f) < 1e-4f);
    conn.enabled_mask &= ~(1U << gravity_slot);
    for (int32_t degrees = 0; degrees <= 360; degrees += 90) {
        int32_t level = 2;
        memcpy(rec + 8, &degrees, 4);
        memcpy(rec + 20, &level, 4);
        sfw_decode_and_broadcast(compass_slot, rec);
        struct sd_asensor_event e;
        assert(recv(fd[1], &e, sizeof(e), 0) == sizeof(e));
        assert(e.type == 3 && e.u.vec.x == degrees % 360 && e.u.vec.status == 2);
        assert(e.u.vec.y == 0 && e.u.vec.z == 0);
        assert(recv(fd[1], &e, sizeof(e), 0) == sizeof(e));
        assert(e.type == 11 && e.u.data[4] == -1);
        float z = e.u.data[2], w = e.u.data[3];
        assert(fabsf(w*w + z*z - 1) < 1e-5f);
        float angle = atan2f(-2*z*w, 1-2*z*z);
        assert(cosf(angle - degrees * 0.01745329252f) > 0.99999f);
    }
    gravity.timestamp = 0;
    sfw_decode_and_broadcast(compass_slot, rec);
    struct sd_asensor_event e;
    assert(recv(fd[1], &e, sizeof(e), 0) < 0 && errno == EAGAIN);
    puts("Compass tests passed");
    return 0;
}
