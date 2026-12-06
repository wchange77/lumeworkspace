/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Regression test for the lume-capture run loop: when the hub bus (stdin) goes
 * away while a key is held, the target machine must see the key released at
 * once, and the adapter must stop feeding the dongle's host watchdog.
 *
 * src/main_capture.c is compiled into this test with main() renamed, so the
 * real run loop runs. Only the binder's serial transport is replaced: frames
 * go to a model of the dongle driven by the real firmware session logic
 * (hw/esp-hid/src/lume_ehid_hid.c), which reports what the target would see.
 */

#define main lume_capture_cli_main
#define lume_capture_esp_hid_init lume_capture_test_esp_hid_init
#include "main_capture.c"
#undef main
#undef lume_capture_esp_hid_init

#include "lume_ehid_frame.h"
#include "lume_ehid_hid.h"

#include <pthread.h>
#include <time.h>

void lume_capture_esp_hid_init(LumeCaptureEspHidBinder* binder, const LumeEspHidHooks* hooks);

#define CHECK(expr)                                                            \
    do {                                                                       \
        if (!(expr)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);    \
            abort();                                                           \
        }                                                                      \
    } while (0)

#define TILE_ID_STR "7"
/* Real-time deadline for "the target sees the key released". Expected: about one
 * run-loop pass (tens of ms) when RELEASE_ALL arrives, about the dongle's 1 s host
 * timeout when it is lost. Wide enough for a loaded CI runner, and still far below
 * the adapter's 30 s idle timeout, which is the only thing that released the key
 * before the fix. */
#define RELEASE_DEADLINE_MS 10000u
#define KEY_DOWN_LINE                                                          \
    "{\"v\":1,\"type\":\"input.event\",\"tile_id\":" TILE_ID_STR               \
    ",\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":4,\"down\":true}\n"

typedef struct Dongle {
    pthread_mutex_t mu;
    LumeEhidSession fw;
    bool key_down;            /* last keyboard report the target machine received */
    bool bus_closed;          /* test closed the hub bus */
    bool lose_release_all;    /* drop RELEASE_ALL written after the bus closed */
    unsigned release_alls;
    unsigned release_after_close;
    unsigned heartbeats_before_release; /* after the bus closed, before RELEASE_ALL */
    unsigned heartbeats_after_release;
} Dongle;

static Dongle g_dongle;

static bool dongle_usb_send(void* ctx, const LumeEhidUsbReport* report) {
    Dongle* d = (Dongle*)ctx;
    if (report->itf == LUME_EHID_ITF_KEYBOARD) {
        bool down = false;
        for (uint8_t i = 0u; i < report->len; ++i) {
            down = down || report->data[i] != 0u;
        }
        d->key_down = down;
    }
    return true;
}

static int dongle_open(void* ctx, const char* dev_path) {
    (void)ctx;
    (void)dev_path;
    return 0;
}

static int dongle_write(void* ctx, const uint8_t* frame, size_t len) {
    Dongle* d = (Dongle*)ctx;
    uint8_t cmd = 0u;
    const uint8_t* data = NULL;
    size_t dlen = 0u;
    if (lume_ehid_frame_parse(frame, len, &cmd, &data, &dlen) != (int)len) {
        return -EIO;
    }
    int rc = 0;
    pthread_mutex_lock(&d->mu);
    if (cmd == LUME_EHID_CMD_RELEASE_ALL) {
        d->release_alls++;
        if (d->bus_closed) {
            d->release_after_close++;
            if (d->lose_release_all) {
                rc = -EIO;
            }
        }
    } else if (cmd == LUME_EHID_CMD_HEARTBEAT && d->bus_closed) {
        if (d->release_after_close > 0u) {
            d->heartbeats_after_release++;
        } else {
            d->heartbeats_before_release++;
        }
    }
    if (rc == 0) {
        uint8_t nak = LUME_EHID_NAK_OK;
        (void)lume_ehid_session_frame(&d->fw, (uint32_t)lume_capture_now_ms(), cmd, data, dlen,
                                      dongle_usb_send, d, &nak);
    }
    pthread_mutex_unlock(&d->mu);
    return rc;
}

/* Replaces the binder init called by the run loop: same binder, mock transport. */
void lume_capture_test_esp_hid_init(LumeCaptureEspHidBinder* binder, const LumeEspHidHooks* hooks) {
    (void)hooks;
    LumeEspHidHooks test_hooks;
    memset(&test_hooks, 0, sizeof(test_hooks));
    test_hooks.open_fn = dongle_open;
    test_hooks.write_fn = dongle_write;
    test_hooks.ctx = &g_dongle;
    lume_capture_esp_hid_init(binder, &test_hooks);
}

static void sleep_10ms(void) {
    struct timespec ts = {0, 10 * 1000 * 1000};
    (void)nanosleep(&ts, NULL);
}

typedef enum DongleProbe {
    PROBE_BOUND,
    PROBE_KEY_DOWN,
    PROBE_KEY_UP
} DongleProbe;

/* Runs the firmware poll loop (as the dongle does with no UART data) until the
 * probe holds or timeout_ms elapses. Returns whether the probe held. */
static bool dongle_wait(Dongle* d, DongleProbe probe, uint64_t timeout_ms) {
    uint64_t deadline = lume_capture_now_ms() + timeout_ms;
    for (;;) {
        uint64_t now = lume_capture_now_ms();
        pthread_mutex_lock(&d->mu);
        (void)lume_ehid_session_poll(&d->fw, (uint32_t)now, dongle_usb_send, d);
        bool hit = (probe == PROBE_BOUND && d->release_alls > 0u) ||
                   (probe == PROBE_KEY_DOWN && d->key_down) ||
                   (probe == PROBE_KEY_UP && !d->key_down);
        pthread_mutex_unlock(&d->mu);
        if (hit) {
            return true;
        }
        if (now >= deadline) {
            return false;
        }
        sleep_10ms();
    }
}

static void* adapter_thread(void* arg) {
    static char* argv[] = {
        (char*)"lume-capture", (char*)"--run", (char*)"--backend", (char*)"virtual",
        (char*)"--tile-id", (char*)TILE_ID_STR, (char*)"--esp-hid", (char*)"/dev/ttyACM0", NULL
    };
    *(int*)arg = lume_capture_cli_main(8, argv);
    return NULL;
}

static void run_bus_loss_case(bool lose_release_all, uint64_t key_up_deadline_ms) {
    Dongle* d = &g_dongle;
    memset(&d->fw, 0, sizeof(d->fw));
    d->key_down = false;
    d->bus_closed = false;
    d->lose_release_all = lose_release_all;
    d->release_alls = 0u;
    d->release_after_close = 0u;
    d->heartbeats_before_release = 0u;
    d->heartbeats_after_release = 0u;

    int bus[2];
    CHECK(pipe(bus) == 0);
    CHECK(dup2(bus[0], STDIN_FILENO) == STDIN_FILENO);
    close(bus[0]);

    g_stop_flag = 0;
    int adapter_rc = -1;
    pthread_t thr;
    CHECK(pthread_create(&thr, NULL, adapter_thread, &adapter_rc) == 0);

    /* Bind emits a neutral RELEASE_ALL; then the hub presses and holds 'A'. */
    CHECK(dongle_wait(d, PROBE_BOUND, 5000u));
    CHECK(write(bus[1], KEY_DOWN_LINE, strlen(KEY_DOWN_LINE)) == (ssize_t)strlen(KEY_DOWN_LINE));
    CHECK(dongle_wait(d, PROBE_KEY_DOWN, 5000u));

    /* Hub dies with the key still held. The dongle lock is held across the close so
     * every frame is counted as written either before or after it. */
    pthread_mutex_lock(&d->mu);
    d->bus_closed = true;
    close(bus[1]);
    pthread_mutex_unlock(&d->mu);
    uint64_t t_closed = lume_capture_now_ms();

    bool released = dongle_wait(d, PROBE_KEY_UP, key_up_deadline_ms);
    fprintf(stderr, "bus_loss(lose_release_all=%d): key %s %llu ms after bus close\n",
            lose_release_all ? 1 : 0, released ? "released" : "STILL HELD",
            (unsigned long long)(lume_capture_now_ms() - t_closed));
    CHECK(released);

    /* Longer than the dongle's host timeout: nothing may revive or keep alive the session. */
    CHECK(!dongle_wait(d, PROBE_KEY_DOWN, LUME_EHID_HOST_TIMEOUT_MS + 500u));
    pthread_mutex_lock(&d->mu);
    unsigned release_after_close = d->release_after_close;
    unsigned heartbeats_before_release = d->heartbeats_before_release;
    unsigned heartbeats_after_release = d->heartbeats_after_release;
    pthread_mutex_unlock(&d->mu);
    CHECK(release_after_close >= 1u);
    /* RELEASE_ALL is written in the run-loop pass that sees the bus close. A heartbeat
     * already in flight when the bus closes can land after it, and the pass that sees
     * the close may send its own heartbeat first if the runner stalled for a full
     * heartbeat interval: two at most. Before the fix they continued until the idle
     * timeout. */
    CHECK(heartbeats_before_release <= 2u);
    CHECK(heartbeats_after_release == 0u);

    g_stop_flag = 1;
    CHECK(pthread_join(thr, NULL) == 0);
    CHECK(adapter_rc == 0);
}

int main(void) {
    CHECK(pthread_mutex_init(&g_dongle.mu, NULL) == 0);

    /* RELEASE_ALL reaches the dongle: the key is up at once. */
    run_bus_loss_case(false, RELEASE_DEADLINE_MS);

    /* RELEASE_ALL is lost on the wire: with no heartbeat feeding it, the dongle's
     * own host watchdog still drops the key. */
    run_bus_loss_case(true, LUME_EHID_HOST_TIMEOUT_MS + RELEASE_DEADLINE_MS);

    printf("test_capture_bus_loss OK\n");
    return 0;
}
