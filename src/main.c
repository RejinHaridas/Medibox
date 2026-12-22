#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/random/random.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/uuid.h>
#include <bluetooth/services/nus.h>
#include <string.h>

#define NUM_SLOTS   10
#define ALARM_MS    (2 * 60 * 1000)          /* LED stays on for 2 minutes */
#define DEVICE_NAME CONFIG_BT_DEVICE_NAME

#define NUS_SRV_UUID_VAL \
    BT_UUID_128_ENCODE(0x6e400001, 0xb5a3, 0xf393, 0xe0a9, 0xe50e24dcca9e)

/* ================= EVENT-DRIVEN DESIGN =================
 * The main loop no longer wakes every 250 ms. It sleeps on wake_sem and is
 * woken by:
 *   - a BLE command            (nus_received gives the semaphore)
 *   - the Hall sensor          (GPIO interrupt, armed only while an alarm rings)
 *   - the timeout itself       (next_wait_ms() = time until the next alarm minute,
 *                               the end of a 2-minute window, or pending BLE work)
 * Debug builds (UART console on) still wake every 250 ms to poll the UART for 'T'.
 * ======================================================= */
K_SEM_DEFINE(wake_sem, 0, 1);

/* Advertising interval while waiting for the phone: about 1.0 - 1.2 s.
 * (BT_LE_ADV_CONN_FAST_1 was 30 - 60 ms.) For faster discovery set these to
 * BT_GAP_ADV_FAST_INT_MIN_2 / BT_GAP_ADV_FAST_INT_MAX_2 (100 - 150 ms). */
//#define ADV_INT_MIN     BT_GAP_ADV_SLOW_INT_MIN
//#define ADV_INT_MAX     BT_GAP_ADV_SLOW_INT_MAX

#define ADV_INT_MIN  BT_GAP_ADV_FAST_INT_MIN_1
#define ADV_INT_MAX  BT_GAP_ADV_FAST_INT_MAX_1

/* Connection parameters requested after connecting (the phone may refuse):
 * 100-200 ms interval (units of 1.25 ms), up to 4 skipped events, 4 s timeout. */
#define CONN_INT_MIN    80
#define CONN_INT_MAX    160
#define CONN_LATENCY    4
#define CONN_TIMEOUT    400

/* GPIO0 pin of each slot's LED, -1 = not wired yet. (5 and 4, not 05 and 04:
 * a leading zero makes a C number octal.) */
static const int8_t led_pin[NUM_SLOTS] = {31, 30, 29, 28, 27, 26, 25, 24, 23, 22};

/* Buzzer: one shared pin, sounds whenever any slot's alarm is active.
 * BUZZER_ON_LEVEL = pin level that turns it ON (HIGH, as in your last version). */
#define BUZZER_PIN       15
#define BUZZER_ON_LEVEL  1

//Structure or the state of each slot. Each slot has a time of day (minute) and a state (enabled, fired, active). The state is protected by a mutex.
struct slot {
    bool enabled;
    uint16_t minute;      /* minute of day, 0..1439 */
    bool fired;           /* already fired during the matching minute */
    bool active;          /* LED on, waiting for "taken" */
    int64_t started_ms;
};

static struct slot slots[NUM_SLOTS]; // Creating the array of slots.
static K_MUTEX_DEFINE(mtx); // Mutex protecting the state of the slots.
static struct bt_conn *cur_conn; // Pointer to the current BLE connection, protected by the mutex.

static const struct device *gpio0 = DEVICE_DT_GET(DT_NODELABEL(gpio0)); // GPIO port for the LEDs, buzzer and Hall sensor.

/* The UART device only exists when the console is enabled. */
#if defined(CONFIG_UART_CONSOLE)
static const struct device *cons = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
#endif

/* ---------- clock: time of day = offset + uptime ---------- */
static volatile int32_t time_offset_s; // Offset in seconds from the system uptime to the current time of day.
static volatile bool time_synced; // True once the phone has sent the time.

static uint32_t now_secs(void) //Return the current time of the day
{
    int32_t t = (time_offset_s + (int32_t)(k_uptime_get() / 1000)) % 86400; // 86400 = seconds in a day
    return (uint32_t)(t < 0 ? t + 86400 : t); // Wrap to 24 hours
}

/* ---------- messages to the app (queued, sent from main loop) ---------- */
struct out_msg { uint8_t len; char data[31]; }; // One message to the app
K_MSGQ_DEFINE(outq, sizeof(struct out_msg), 16, 4); // Queue holding up to 16 messages

static void out(const char *s) // send a string out to the app via the message queue
{
    struct out_msg m;
    size_t n = strlen(s);

    if (n > sizeof(m.data)) {
        n = sizeof(m.data); // truncate
    }
    memcpy(m.data, s, n);
    m.len = (uint8_t)n;
    k_msgq_put(&outq, &m, K_NO_WAIT); // never blocks
}

static void out_n(const char *tag, int n) //send string with number to the app via the queue ex ALARM 1
{
    char b[20];

    snprintk(b, sizeof(b), "%s %d\n", tag, n);
    out(b);
}

static void drain_out(void) // pull the messages from the queue and send them to the app via BLE NUS service
{
    static uint8_t off;   /* bytes of the first message already sent (for retry) */
    struct out_msg m;

    while (k_msgq_peek(&outq, &m) == 0) {
        struct bt_conn *c = NULL;

        k_mutex_lock(&mtx, K_FOREVER);
        if (cur_conn) {
            c = bt_conn_ref(cur_conn);
        }
        k_mutex_unlock(&mtx);

        if (c) {
            while (off < m.len) {
                uint8_t chunk = m.len - off;

                if (chunk > 20) {
                    chunk = 20;         /* fits the default 23-byte ATT MTU */
                }
                int err = bt_nus_send(c, (uint8_t *)&m.data[off], chunk);

                if (err == -ENOMEM) {   /* BLE buffers full, retry next round */
                    bt_conn_unref(c);
                    return;
                }
                if (err) {
                    break;              /* not subscribed etc: drop the message */
                }
                off += chunk;
            }
            bt_conn_unref(c);
        }
        off = 0;
        k_msgq_get(&outq, &m, K_NO_WAIT);   /* sent, or dropped if not connected */
    }
}

/* ---------- event log (taken / missed), sent to the app on "LOG GET n" ---------- */
#define EVLOG_SIZE 32                 /* last 32 events kept in RAM */

struct evrec {
    uint32_t seq;
    uint32_t t_s;                     /* uptime seconds when it happened */
    uint16_t minute;                  /* alarm time of that slot, minute of day */
    uint8_t  slot;                    /* 0..9 */
    char     type;                    /* 'T' taken, 'M' missed */
};

static struct evrec evlog[EVLOG_SIZE];
static uint32_t next_seq = 1;
static uint16_t boot_id;              /* changes on every reboot, the app uses it to spot a restart */
static atomic_t log_req;              /* set by the BLE thread: first seq wanted, 0 = none */
static bool log_active;
static uint32_t log_cur, log_last, log_now_s;

static void evlog_init(void)
{
    boot_id = (uint16_t)sys_rand32_get();
}

/* main thread only (called from process_alarms and take_slot) */
static void evlog_add(int slot, uint16_t minute, char type)
{
    struct evrec *e = &evlog[(next_seq - 1) % EVLOG_SIZE];

    e->seq = next_seq;
    e->t_s = (uint32_t)(k_uptime_get() / 1000);
    e->minute = minute;
    e->slot = (uint8_t)slot;
    e->type = type;
    next_seq++;
    printk("evlog: seq %u slot %d %c\n", (unsigned)e->seq, slot + 1, type);
}

/* main thread: turns a "LOG GET" request into EV lines, a few per loop,
 * so the 16-message queue never overflows */
static void log_pump(void)
{
    uint32_t req = (uint32_t)atomic_set(&log_req, 0);

    if (req) {
        uint32_t last  = next_seq - 1;
        uint32_t first = (last > EVLOG_SIZE) ? (last - EVLOG_SIZE + 1) : 1;

        log_cur = (req < first) ? first : req;
        log_last = last;
        log_now_s = (uint32_t)(k_uptime_get() / 1000);
        log_active = true;
    }

    while (log_active && k_msgq_num_free_get(&outq) > 0) {
        char b[32];

        if (log_cur <= log_last) {
            const struct evrec *e = &evlog[(log_cur - 1) % EVLOG_SIZE];

            snprintk(b, sizeof(b), "EV %u %u %u %02u:%02u %c\n",
                     (unsigned)e->seq, (unsigned)(log_now_s - e->t_s),
                     (unsigned)e->slot + 1,
                     (unsigned)(e->minute / 60), (unsigned)(e->minute % 60),
                     e->type);
            log_cur++;
        } else {
            snprintk(b, sizeof(b), "LOG END %u %04x\n",
                     (unsigned)log_last, (unsigned)boot_id);
            log_active = false;
        }
        out(b);
    }
}

/* ---------- LED / alarm logic ---------- */
static void led_set(int i, bool on)
{
    if (led_pin[i] >= 0) {
        gpio_pin_set_raw(gpio0, led_pin[i], on ? 1 : 0);
    }
}

static volatile bool alarm_any;   /* true while at least one slot is active */

static void buzzer_update(void)
{
    static int last_level = -1;
    int level = alarm_any ? BUZZER_ON_LEVEL : !BUZZER_ON_LEVEL;

    if (level == last_level) {
        return;                     /* only touch the pin when something changes */
    }
    last_level = level;
    printk("Buzzer: P0.%d -> %d (%s)\n", BUZZER_PIN, level,
           (level == BUZZER_ON_LEVEL) ? "ON" : "OFF");
    gpio_pin_set_raw(gpio0, BUZZER_PIN, level);
}

static void process_alarms(void)
{
    if (!time_synced) { // if the time is not synced, there is nothing to compare against
        return;
    }
    uint32_t mod = now_secs() / 60; // get the current minute of the day (0..1439)
    int64_t now_ms = k_uptime_get(); // get the current uptime in milliseconds

    k_mutex_lock(&mtx, K_FOREVER); // protect the state of the slots while processing alarms
    for (int i = 0; i < NUM_SLOTS; i++) {
        struct slot *s = &slots[i];

        if (s->active) {
            if (now_ms - s->started_ms >= ALARM_MS) { // ringing for 2 minutes already
                s->active = false;
                led_set(i, false);
                printk("Slot %d: NOT taken (2 min over)\n", i + 1);
                evlog_add(i, s->minute, 'M');
                out_n("MISSED", i + 1);
            }
            continue;
        }
        if (s->enabled && mod == s->minute) { // enabled and it is the alarm minute
            if (!s->fired) { // fire only once per matching minute
                s->fired = true;
                s->active = true;
                s->started_ms = now_ms;
                led_set(i, true);
                printk("Slot %d: ALARM, LED on\n", i + 1);
                out_n("ALARM", i + 1);
            }
        } else {
            s->fired = false;
        }
    }

    alarm_any = false; // recompute whether any slot is still active
    for (int i = 0; i < NUM_SLOTS; i++) {
        if (slots[i].active) {
            alarm_any = true;
            break;
        }
    }
    k_mutex_unlock(&mtx);
}

/* Call with mtx held. Returns true if the slot had an active alarm. */
static bool take_slot(int i)
{
    if (!slots[i].active) {
        return false;
    }
    slots[i].active = false;
    led_set(i, false);
    printk("Slot %d: medicine TAKEN, LED off\n", i + 1);
    evlog_add(i, slots[i].minute, 'T');
    out_n("TAKEN", i + 1); // send Taken message to app
    return true;
}

#if defined(CONFIG_UART_CONSOLE)
/* UART 'T': manually simulates "lid opened" (same effect as the Hall sensor
 * detecting the magnet). Clears every currently active alarm. Debug builds only,
 * because reading the UART keeps its receiver running, which costs power. */
static void medicine_taken(void)
{
    bool any = false;

    k_mutex_lock(&mtx, K_FOREVER);
    for (int i = 0; i < NUM_SLOTS; i++) {
        if (take_slot(i)) {
            any = true;
        }
    }
    k_mutex_unlock(&mtx);
    if (!any) {
        printk("No active alarm\n");
    }
}
#endif

/* ---------- Hall sensor (A3144) : interrupt driven, armed only while an alarm rings ----------
 * HALL_MAGNET_LEVEL is the raw pin level that means "magnet detected"
 * (0 = sensor OUT pulled low by the magnet, with the internal pull-up).
 *
 * The pin interrupt is switched on when a slot's alarm starts and switched off
 * when it ends, so the CPU is never woken for the sensor while idle, and never
 * polls it while ringing. Level-triggered, so it uses the chip's low-power
 * pin-sense mechanism. The ISR switches it off again, then wakes the main loop.
 */
#define HALL_MAGNET_LEVEL 0
#define HALL_INT_FLAGS    (HALL_MAGNET_LEVEL ? GPIO_INT_LEVEL_HIGH : GPIO_INT_LEVEL_LOW)

/* GPIO0 pin of each slot's Hall sensor, -1 = not wired. Only slot 1 (P0.16) for now. */
static const int8_t lid_pin[NUM_SLOTS] = {15, 14, 13, 12, 11, 10, 9, 8, 7, 6}; /* P0.15..P0.06 */

static volatile bool lid_irq_on[NUM_SLOTS];   /* interrupt currently armed for this slot */
static bool lid_irq_ok = true;                /* false -> interrupt not supported, fall back to polling */
static struct gpio_callback lid_cb;

static void lid_isr(const struct device *port, struct gpio_callback *cb, gpio_port_pins_t pins)
{
    for (int i = 0; i < NUM_SLOTS; i++) {
        if (lid_pin[i] >= 0 && lid_irq_on[i] && (pins & BIT(lid_pin[i]))) {
            gpio_pin_interrupt_configure(port, lid_pin[i], GPIO_INT_DISABLE); /* level IRQ would re-fire */
            lid_irq_on[i] = false;
        }
    }
    k_sem_give(&wake_sem);
}

/* main thread: arm the interrupt while a slot is active, disarm otherwise */
static void lid_irq_update(void)
{
    for (int i = 0; i < NUM_SLOTS; i++) {
        if (lid_pin[i] < 0 || !lid_irq_ok) {
            continue;
        }
        bool want = slots[i].active;

        if (want == lid_irq_on[i]) {
            continue;
        }
        int err = gpio_pin_interrupt_configure(gpio0, lid_pin[i],
                                               want ? HALL_INT_FLAGS : GPIO_INT_DISABLE);
        if (err) {
            printk("Hall interrupt not available (%d), falling back to polling\n", err);
            lid_irq_ok = false;
        } else {
            lid_irq_on[i] = want;
        }
    }
}

static void lid_poll(void) // runs whenever the loop wakes: checks the pin of every active slot
{
    for (int i = 0; i < NUM_SLOTS; i++) {
        if (lid_pin[i] < 0 || !slots[i].active) { // skip slots that are not wired or not active
            continue;
        }

        int raw = gpio_pin_get_raw(gpio0, lid_pin[i]);

        if (raw == HALL_MAGNET_LEVEL) { // magnet detected -> medicine taken
            k_mutex_lock(&mtx, K_FOREVER);
            if (take_slot(i)) {
                printk("Slot %d: lid opened (magnet detected) -> medicine TAKEN\n", i + 1);
            }
            k_mutex_unlock(&mtx);
        }
    }
}

/* ---------- how long may the main loop sleep? ----------
 * Returns the time in ms until something needs doing:
 *   - pending BLE work (queued messages / log transfer)  -> 20 ms
 *   - the 2-minute window of a ringing slot ends
 *   - the start of the next enabled alarm minute
 *   - the end of a minute in which an alarm already fired (so 'fired' is cleared)
 * Capped at 60 s as a safety net, and at 250 ms in debug builds (UART polling).
 * Anything that changes the schedule (TIME, ALM) wakes the loop through wake_sem. */
static int32_t next_wait_ms(void)
{
    int64_t wait = 60000;
    int64_t now_ms = k_uptime_get();

    if (k_msgq_num_used_get(&outq) > 0 || log_active || atomic_get(&log_req)) {
        return 20;
    }

    if (time_synced) {
        uint32_t secs = now_secs();
        int32_t cur_min = (int32_t)(secs / 60);
        int64_t into_min = (int64_t)(secs % 60) * 1000 + (now_ms % 1000); /* ms since this minute began */

        k_mutex_lock(&mtx, K_FOREVER);
        for (int i = 0; i < NUM_SLOTS; i++) {
            const struct slot *s = &slots[i];
            int64_t w;

            if (s->active) {
                w = ALARM_MS - (now_ms - s->started_ms);            /* when its 2 minutes run out */
            } else if (s->enabled) {
                int32_t d = ((int32_t)s->minute - cur_min + 1440) % 1440;

                if (d == 0 && !s->fired) {
                    w = 0;                                          /* due right now */
                } else if (d == 0) {
                    w = 60000 - into_min + 10;                      /* fired: wake after this minute */
                } else {
                    w = (int64_t)d * 60000 - into_min + 10;         /* start of the alarm minute */
                }
            } else {
                continue;
            }
            if (w < wait) {
                wait = w;
            }
        }
        k_mutex_unlock(&mtx);
    }

    if (!lid_irq_ok && alarm_any && wait > 100) {
        wait = 100;                                                 /* Hall interrupt unavailable: poll */
    }
#if defined(CONFIG_UART_CONSOLE)
    if (wait > 250) {
        wait = 250;                                                 /* debug build polls the UART */
    }
#endif
    return (int32_t)(wait < 1 ? 1 : wait);
}

/* ---------- command parser ---------- */
static bool rd_uint(const char **p, unsigned *v) // read an unsigned integer from *p, advance *p past it
{
    const char *s = *p;
    unsigned x = 0;
    bool any = false;

    while (*s >= '0' && *s <= '9') {
        x = x * 10 + (unsigned)(*s - '0');
        s++;
        any = true;
    }
    if (any) {
        *v = x;
        *p = s;
    }
    return any;
}

static void skip_sp(const char **p) // skip spaces
{
    while (**p == ' ') {
        (*p)++;
    }
}

static bool rd_hm(const char **p, unsigned *h, unsigned *m) // read HH:MM
{
    if (!rd_uint(p, h) || **p != ':') {
        return false;
    }
    (*p)++;
    return rd_uint(p, m) && *h < 24 && *m < 60;
}

static void handle_cmd(char *line) // handle a command received over BLE
{
    size_t n = strlen(line);
    const char *p = line;

    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' ')) {   // trim trailing whitespace
        line[--n] = '\0';
    }

    if (strncmp(p, "TIME ", 5) == 0) {                 /* TIME HH:MM:SS */
        unsigned h = 0, m = 0, s = 0;
        bool ok;

        p += 5;
        skip_sp(&p);
        ok = rd_hm(&p, &h, &m);
        if (ok && *p == ':') {
            p++;
            ok = rd_uint(&p, &s) && s < 60;
        }
        if (ok) {
            time_offset_s = (int32_t)(h * 3600 + m * 60 + s) -
                            (int32_t)(k_uptime_get() / 1000);
            time_synced = true;
            printk("Time synced to %02u:%02u:%02u\n", h, m, s);
            out("OK TIME\n");
        } else {
            out("ERR TIME\n");
        }
    } else if (strncmp(p, "ALM ", 4) == 0) {           /* ALM n HH:MM e */
        unsigned i = 0, h = 0, m = 0, e = 0;
        bool ok;

        p += 4;
        skip_sp(&p);
        ok = rd_uint(&p, &i);
        skip_sp(&p);
        ok = ok && rd_hm(&p, &h, &m);
        skip_sp(&p);
        ok = ok && rd_uint(&p, &e) && i >= 1 && i <= NUM_SLOTS && e <= 1;
        if (ok) {
            struct slot *s = &slots[i - 1];
            uint16_t mod = (uint16_t)(h * 60 + m);

            k_mutex_lock(&mtx, K_FOREVER);
            if (mod != s->minute) { // new time -> allow the alarm to fire again
                s->fired = false;
            }
            s->minute = mod;
            s->enabled = e;
            if (!e && s->active) { // disabled while ringing -> stop it
                s->active = false;
                led_set(i - 1, false);
            }
            k_mutex_unlock(&mtx);
            printk("Slot %u set to %02u:%02u, %s\n", i, h, m, e ? "on" : "off");
            out_n("OK ALM", (int)i);
        } else {
            out("ERR ALM\n");
        }
    } else if (strcmp(p, "GET") == 0) {                /* read all slots back */
        for (int i = 0; i < NUM_SLOTS; i++) {
            char b[20];

            snprintk(b, sizeof(b), "S %d %02u:%02u %u\n", i + 1,
                     slots[i].minute / 60, slots[i].minute % 60, slots[i].enabled);
            out(b);
        }
    } else if (strncmp(p, "LOG GET ", 8) == 0) {       /* LOG GET n */
        unsigned from = 0;

        p += 8;
        skip_sp(&p);
        if (rd_uint(&p, &from) && from >= 1) {
            printk("LOG GET from %u (next_seq %u)\n", from, (unsigned)next_seq);
            atomic_set(&log_req, (atomic_val_t)from);   /* main loop sends the reply */
        } else {
            out("ERR LOG\n");
        }
    } else {
        out("ERR CMD\n");
    }
}

/* ---------- BLE ---------- */
static const struct bt_data ad[] = { // advertisement data: flags + complete device name
    BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
    BT_DATA(BT_DATA_NAME_COMPLETE, DEVICE_NAME, sizeof(DEVICE_NAME) - 1),
};
static const struct bt_data sd[] = { // scan response data: the NUS service UUID
    BT_DATA_BYTES(BT_DATA_UUID128_ALL, NUS_SRV_UUID_VAL),
};

static void start_adv(void) // start advertising, retrying up to 5 times if it fails
{
    int err;

    for (int tries = 0; tries < 5; tries++) {
        err = bt_le_adv_start(BT_LE_ADV_PARAM(BT_LE_ADV_OPT_CONN, ADV_INT_MIN, ADV_INT_MAX, NULL),
                              ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));
        if (err == 0 || err == -EALREADY) {
            printk("Advertising %s (err %d)\n", DEVICE_NAME, err);
            return;
        }
        printk("Advertising start failed (err %d), retrying...\n", err);
        k_sleep(K_MSEC(100));
    }
    printk("Advertising %s FAILED after retries\n", DEVICE_NAME);
}

static void connected(struct bt_conn *conn, uint8_t err) // called when a BLE connection is established
{
    if (err) {
        printk("Connection failed (err %u)\n", err);
        return;
    }
    k_mutex_lock(&mtx, K_FOREVER);
    cur_conn = bt_conn_ref(conn);
    k_mutex_unlock(&mtx);
    printk("Connected\n");

    /* ask the phone for a slower connection with slave latency (it may refuse) */
    bt_conn_le_param_update(conn, BT_LE_CONN_PARAM(CONN_INT_MIN, CONN_INT_MAX,
                                                   CONN_LATENCY, CONN_TIMEOUT));
}

static void adv_work_handler(struct k_work *work) // restart advertising after a disconnection
{
    start_adv();
}
K_WORK_DEFINE(adv_work, adv_work_handler);

static void disconnected(struct bt_conn *conn, uint8_t reason) // called when the BLE connection drops
{
    printk("Disconnected (reason %u)\n", reason);
    k_mutex_lock(&mtx, K_FOREVER);
    if (cur_conn) {
        bt_conn_unref(cur_conn);
        cur_conn = NULL;
    }
    k_mutex_unlock(&mtx);
    k_work_submit(&adv_work); // restart advertising from the system workqueue, not from this callback
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
    .connected = connected,
    .disconnected = disconnected,
};

static void nus_received(struct bt_conn *conn, const uint8_t *const data, uint16_t len) // data written by the phone
{
    char buf[24];
    uint16_t n = (len < sizeof(buf) - 1) ? len : sizeof(buf) - 1;

    memcpy(buf, data, n);
    buf[n] = '\0';
    printk("BLE RX: %s\n", buf);
    handle_cmd(buf);
    k_sem_give(&wake_sem);   /* wake the main loop: send the reply, re-plan the next alarm */
}

static struct bt_nus_cb nus_cb = { .received = nus_received };

/* ---------- main ---------- */
int main(void)
{
#if defined(CONFIG_UART_CONSOLE)
    int64_t last_print = 0;
#endif

    printk("FW build: %s %s\n", __DATE__, __TIME__);

    if (device_is_ready(gpio0)) {
        uint32_t lid_mask = 0;

        /* buzzer starts in its OFF state */
        gpio_pin_configure(gpio0, BUZZER_PIN, GPIO_OUTPUT_INACTIVE);
        gpio_pin_set_raw(gpio0, BUZZER_PIN, !BUZZER_ON_LEVEL);

        for (int i = 0; i < NUM_SLOTS; i++) {
            if (led_pin[i] >= 0) {
                gpio_pin_configure(gpio0, led_pin[i], GPIO_OUTPUT_INACTIVE);
            }
            if (lid_pin[i] >= 0) {
                gpio_pin_configure(gpio0, lid_pin[i], GPIO_INPUT | GPIO_PULL_UP);
                lid_mask |= BIT(lid_pin[i]);
            }
        }
        if (lid_mask) {
            gpio_init_callback(&lid_cb, lid_isr, lid_mask);
            gpio_add_callback(gpio0, &lid_cb);
        }
    }

    int err = bt_enable(NULL);

    if (err) {
        printk("bt_enable failed (%d)\n", err);
        return 0;
    }
    err = bt_nus_init(&nus_cb);
    if (err) {
        printk("bt_nus_init failed (%d)\n", err);
        return 0;
    }
    start_adv();
    evlog_init();
    printk("Ready. Open the lid (or send 'T') to mark medicine taken.\n");

    while (1) {
#if defined(CONFIG_UART_CONSOLE)
        unsigned char c;

        while (device_is_ready(cons) && uart_poll_in(cons, &c) == 0) {
            if (c == 'T' || c == 't') {
                medicine_taken();
            }
        }
#endif
        lid_poll();          /* take any active slot whose magnet is present */
        process_alarms();    /* fire due alarms, expire 2-minute windows */
        lid_irq_update();    /* arm the Hall interrupt for slots that are now ringing */
        buzzer_update();
        log_pump();
        drain_out();

#if defined(CONFIG_UART_CONSOLE)
        if (k_uptime_get() - last_print >= 1000) {
            last_print = k_uptime_get();
            if (time_synced) {
                uint32_t t = now_secs();

                printk("Time %02u:%02u:%02u\n", t / 3600, (t / 60) % 60, t % 60);
            } else {
                printk("Time not synced yet\n");
            }
        }
#endif
        /* Sleep until the next thing is due, or until a BLE command / Hall interrupt wakes us. */
        k_sem_take(&wake_sem, K_MSEC(next_wait_ms()));
    }
    return 0;
}