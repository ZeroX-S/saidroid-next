#define main broker_main
#include "../saildroid-binder-broker.c"
#undef main
#include <assert.h>
#include <math.h>

/* Build with cc -O2 test-compass.c -lm -ldl */
int main(void) {
    sfw_add_sensor("accelerometersensor");
    sfw_add_sensor("compasssensor");
    vector_slot = 2;
    angle2 = atan2f;
    rootf = sqrtf;
    sine = sinf;
    cosine = cosf;
    int fd[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, fd) == 0);
    struct sensor_conn conn = {
        .send_fd = fd[0], .enabled_mask = (1U << compass_slot) | (1U << vector_slot)
    };
    g_sensor_conns = &conn;
    g_sensor_conn_count = 1;
    uint8_t rec[24] = {0};
    float accel[] = {0, 0, 1000};
    memcpy(rec + 8, accel, sizeof(accel));
    sfw_decode_and_broadcast(accel_slot, rec);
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
