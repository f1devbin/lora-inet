#include "app/config.h"
#include "survey_log.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hw/sdcard.h"
#include "nvs.h"

static const char *TAG = "survey_log";

#define QUEUE_LEN        12
#define TASK_STACK       4096
#define TASK_PRIO        2
#define FLASH_FLUSH_S    30
#define REC_SIZE         32
#define SECTOR_SIZE      4096
#define RECS_PER_SECTOR  (SECTOR_SIZE / REC_SIZE)
#define NOTE_CHUNK       22
#define SEQ_EMPTY        0xFFFFFFFFu
#define CLOCK_VALID_S    1700000000   // anything earlier means "clock not set"

#define CMD_START        0xF0
#define CMD_STOP         0xF1

// On-flash record (32 bytes, little endian, CRC16 over bytes 0..29).
typedef struct __attribute__((packed)) {
    uint32_t seq;
    uint16_t session;
    uint8_t  kind;
    uint8_t  profile;     // SREC_NOTE: text length in this chunk
    uint32_t uptime_ms;
    uint32_t unix_s;
    int16_t  rssi_down;
    int8_t   snr_down_q4;
    int16_t  rssi_up;
    int8_t   snr_up_q4;
    uint16_t rtt_ms;
    int8_t   power_dbm;
    uint8_t  bat_pct;
    uint8_t  level;
    uint8_t  peer[2];
    uint8_t  reserved;
    uint16_t crc;
} frec_t;
_Static_assert(sizeof(frec_t) == REC_SIZE, "flash record must be 32 bytes");

typedef struct __attribute__((packed)) {
    uint32_t seq;
    uint16_t session;
    uint8_t  kind;        // SREC_NOTE
    uint8_t  len;
    char     text[NOTE_CHUNK];
    uint16_t crc;
} fnote_t;
_Static_assert(sizeof(fnote_t) == REC_SIZE, "note record must be 32 bytes");

static QueueHandle_t          s_q;
static SemaphoreHandle_t      s_lock;          // flash ring + SD file + status
static const esp_partition_t *s_part;
static uint32_t               s_cap;           // records in the partition
static uint32_t               s_wpos;          // next record index
static uint32_t               s_stored;
static uint32_t               s_seq = 1;
static uint8_t                s_batch[SURVEY_FLASH_BATCH * REC_SIZE];
static int                    s_batch_n;
static int64_t                s_batch_first_us;
static FILE                  *s_file;
static bool                   s_file_dirty;
static int64_t                s_last_sync_us;
static int64_t                s_next_retry_us;
static bool                   s_running;
static slog_status_t          s_st;

// ---------------------------------------------------------------- helpers

static uint16_t crc16(const void *p, size_t n)
{
    return (uint16_t)esp_rom_crc16_le(0, (const uint8_t *)p, n);
}

static uint32_t clock_unix(void)
{
    time_t t = time(NULL);
    return t >= CLOCK_VALID_S ? (uint32_t)t : 0;
}

static const char *kind_name(uint8_t k)
{
    switch (k) {
    case SREC_PING:  return "ping";
    case SREC_LOST:  return "lost";
    case SREC_SKIP:  return "skip";
    case SREC_MARK:  return "mark";
    case SREC_TIME:  return "time";
    case SREC_RX:    return "rx";
    case SREC_START: return "start";
    default:         return "?";
    }
}

static const char *profile_name(uint8_t p)
{
    static const char *const n[] = { "FAST", "BALANCED", "RANGE", "CUSTOM" };
    return p < 4 ? n[p] : "?";
}

// Notes go into CSV and JSON: keep printable text (UTF-8 allowed), drop separators/quotes.
static void sanitize_note(char *s)
{
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c == ',' || c == '"' || c == ';' || c == '\\' || c == 0x7F) {
            *s = ' ';
        }
    }
}

size_t survey_csv_header(char *buf, size_t n)
{
    return (size_t)snprintf(buf, n, "time_utc,unix_s,session,uptime_s,kind,peer,rssi_down,snr_down,rssi_up,snr_up,"
                                    "rtt_ms,level,profile,power_dbm,battery_pct,note\n");
}

static void fmt_time(uint32_t unix_s, char *out, size_t n)
{
    if (!unix_s) {
        out[0] = '\0';
        return;
    }
    time_t t = unix_s;
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, n, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static bool has_radio(uint8_t kind)
{
    return kind == SREC_PING || kind == SREC_RX;
}

size_t survey_csv_line(const survey_rec_t *r, int64_t unix_offset_s, char *buf, size_t n)
{
    uint32_t unix_s = r->unix_s;
    if (!unix_s && unix_offset_s) {
        unix_s = (uint32_t)(unix_offset_s + r->uptime_ms / 1000);
    }
    char ts[24], down[24] = ",", up[24] = ",", rtt[8] = "", bat[8] = "";
    fmt_time(unix_s, ts, sizeof(ts));
    if (has_radio(r->kind)) {
        snprintf(down, sizeof(down), "%d,%.2f", r->rssi_down, r->snr_down_q4 / 4.0);
        if (r->rssi_up != 0x7FFF) {
            snprintf(up, sizeof(up), "%d,%.2f", r->rssi_up, r->snr_up_q4 / 4.0);
        }
        if (r->kind == SREC_PING) {
            snprintf(rtt, sizeof(rtt), "%u", r->rtt_ms);
        }
    }
    if (r->bat_pct != 0xFF) {
        snprintf(bat, sizeof(bat), "%u", r->bat_pct);
    }
    char unix_str[12] = "";
    if (unix_s) {
        snprintf(unix_str, sizeof(unix_str), "%lu", (unsigned long)unix_s);
    }
    return (size_t)snprintf(buf, n, "%s,%s,%u,%.3f,%s,%02X%02X,%s,%s,%s,%u,%s,%d,%s,%s\n",
                            ts, unix_str, r->session, r->uptime_ms / 1000.0, kind_name(r->kind),
                            r->peer[0], r->peer[1], down, up, rtt, r->level, profile_name(r->profile),
                            r->power_dbm, bat, r->note);
}

// ---------------------------------------------------------------- flash ring

static uint32_t rec_seq_at(uint32_t idx)
{
    uint32_t seq = SEQ_EMPTY;
    esp_partition_read(s_part, (size_t)idx * REC_SIZE, &seq, sizeof(seq));
    return seq;
}

static void ring_scan(void)
{
    const uint32_t sectors = s_cap / RECS_PER_SECTOR;
    uint32_t best_sec = 0, best_seq = 0;
    bool any = false;
    uint32_t full = 0;
    for (uint32_t s = 0; s < sectors; s++) {
        uint32_t seq = rec_seq_at(s * RECS_PER_SECTOR);
        if (seq == SEQ_EMPTY) {
            continue;
        }
        full++;
        if (!any || seq > best_seq) {
            best_seq = seq;
            best_sec = s;
            any = true;
        }
    }
    if (!any) {
        s_wpos = 0;
        s_stored = 0;
        return;
    }
    // first empty slot in the newest sector
    uint32_t base = best_sec * RECS_PER_SECTOR, slot = 0;
    uint32_t last_seq = best_seq;
    for (; slot < RECS_PER_SECTOR; slot++) {
        uint32_t seq = rec_seq_at(base + slot);
        if (seq == SEQ_EMPTY) {
            break;
        }
        last_seq = seq;
    }
    s_wpos = (base + slot) % s_cap;
    s_seq = last_seq + 1;
    s_stored = (full - 1) * RECS_PER_SECTOR + slot;
}

// Writes the batch. Caller holds s_lock.
static void ring_flush(void)
{
    if (!s_part || s_batch_n == 0) {
        return;
    }
    for (int i = 0; i < s_batch_n; i++) {
        if (s_wpos % RECS_PER_SECTOR == 0) {
            esp_err_t err = esp_partition_erase_range(s_part, (size_t)s_wpos * REC_SIZE, SECTOR_SIZE);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "flash erase failed: %s", esp_err_to_name(err));
                s_st.dropped += s_batch_n - i;
                break;
            }
            if (s_stored > s_cap - RECS_PER_SECTOR) {
                s_stored = s_cap - RECS_PER_SECTOR;   // the oldest sector is gone
            }
        }
        if (esp_partition_write(s_part, (size_t)s_wpos * REC_SIZE, &s_batch[i * REC_SIZE], REC_SIZE) != ESP_OK) {
            s_st.dropped++;
        } else if (s_stored < s_cap) {
            s_stored++;
        }
        s_wpos = (s_wpos + 1) % s_cap;
    }
    s_batch_n = 0;
}

static void batch_put(const void *rec)
{
    if (s_batch_n >= SURVEY_FLASH_BATCH) {
        ring_flush();
    }
    if (s_batch_n == 0) {
        s_batch_first_us = esp_timer_get_time();
    }
    memcpy(&s_batch[s_batch_n * REC_SIZE], rec, REC_SIZE);
    s_batch_n++;
    if (s_batch_n >= SURVEY_FLASH_BATCH) {
        ring_flush();
    }
}

static void ring_add(const survey_rec_t *r)
{
    frec_t f = {
        .seq = r->seq, .session = r->session, .kind = r->kind, .profile = r->profile,
        .uptime_ms = r->uptime_ms, .unix_s = r->unix_s, .rssi_down = r->rssi_down,
        .snr_down_q4 = r->snr_down_q4, .rssi_up = r->rssi_up, .snr_up_q4 = r->snr_up_q4,
        .rtt_ms = r->rtt_ms, .power_dbm = r->power_dbm, .bat_pct = r->bat_pct, .level = r->level,
        .peer = { r->peer[0], r->peer[1] },
    };
    f.crc = crc16(&f, REC_SIZE - 2);
    batch_put(&f);
    size_t len = strlen(r->note);
    for (size_t off = 0; off < len; off += NOTE_CHUNK) {
        fnote_t n = { .seq = r->seq, .session = r->session, .kind = SREC_NOTE };
        n.len = (uint8_t)(len - off > NOTE_CHUNK ? NOTE_CHUNK : len - off);
        memcpy(n.text, r->note + off, n.len);
        n.crc = crc16(&n, REC_SIZE - 2);
        batch_put(&n);
    }
}

// ---------------------------------------------------------------- SD backend

static void sd_close(void)
{
    if (s_file) {
        fflush(s_file);
        fsync(fileno(s_file));
        fclose(s_file);
        s_file = NULL;
    }
    s_file_dirty = false;
    s_st.sd_file[0] = '\0';
}

// Opens a new session file. Caller holds s_lock.
static bool sd_open(void)
{
    if (!sdcard_mounted() && sdcard_mount() != ESP_OK) {
        return false;
    }
    sdcard_status_t st;
    sdcard_get_status(&st);
    if (st.free_bytes < SURVEY_SD_MIN_FREE) {
        ESP_LOGW(TAG, "SD card full (%llu B free)", (unsigned long long)st.free_bytes);
        s_st.sd_error = true;
        return false;
    }
    mkdir(SURVEY_SD_DIR, 0775);
    char name[40], path[64];
    uint32_t u = clock_unix();
    if (u) {
        time_t t = u;
        struct tm tm;
        gmtime_r(&t, &tm);
        strftime(name, sizeof(name), "survey_%Y%m%d_%H%M%S", &tm);
    } else {
        snprintf(name, sizeof(name), "survey_s%04u", s_st.session);
    }
    struct stat sb;
    for (int k = 1; k < 100; k++) {
        if (k == 1) {
            snprintf(path, sizeof(path), SURVEY_SD_DIR "/%s.csv", name);
        } else {
            snprintf(path, sizeof(path), SURVEY_SD_DIR "/%s_%d.csv", name, k);
        }
        if (stat(path, &sb) != 0) {
            break;
        }
    }
    s_file = fopen(path, "w");
    if (!s_file) {
        ESP_LOGW(TAG, "cannot create %s: errno %d", path, errno);
        s_st.sd_error = true;
        sdcard_unmount();
        return false;
    }
    setvbuf(s_file, NULL, _IOFBF, 2048);
    char hdr[160];
    survey_csv_header(hdr, sizeof(hdr));
    fputs(hdr, s_file);
    strlcpy(s_st.sd_file, strrchr(path, '/') + 1, sizeof(s_st.sd_file));
    s_st.sd_error = false;
    s_last_sync_us = esp_timer_get_time();
    s_file_dirty = true;
    ESP_LOGI(TAG, "logging to %s", path);
    return true;
}

static void sd_fail(const char *what)
{
    ESP_LOGW(TAG, "SD %s failed (errno %d): continuing in the flash buffer", what, errno);
    if (s_file) {
        fclose(s_file);   // may fail as well; the FAT state is rebuilt on the next mount
        s_file = NULL;
    }
    s_file_dirty = false;
    s_st.sd_file[0] = '\0';
    s_st.sd_error = true;
    sdcard_unmount();
    s_st.backend = SLOG_FLASH;
    s_next_retry_us = esp_timer_get_time() + SURVEY_SD_RETRY_S * 1000000LL;
}

static void sd_add(const survey_rec_t *r)
{
    char line[200];
    survey_csv_line(r, 0, line, sizeof(line));
    if (fputs(line, s_file) < 0) {
        sd_fail("write");
        ring_add(r);
        return;
    }
    s_file_dirty = true;
}

static void sd_sync_if_due(int64_t now)
{
    if (!s_file || !s_file_dirty || now - s_last_sync_us < SURVEY_SD_SYNC_S * 1000000LL) {
        return;
    }
    s_last_sync_us = now;
    if (fflush(s_file) != 0 || fsync(fileno(s_file)) != 0) {
        sd_fail("sync");
        return;
    }
    s_file_dirty = false;
}

// ---------------------------------------------------------------- logger task

static uint16_t next_session(void)
{
    nvs_handle_t h;
    uint16_t s = 0;
    if (nvs_open("survey", NVS_READWRITE, &h) == ESP_OK) {
        nvs_get_u16(h, "sess", &s);
        s++;
        nvs_set_u16(h, "sess", s);
        nvs_commit(h);
        nvs_close(h);
    }
    return s;
}

static void handle_start(void)
{
    s_st.session = next_session();
    s_running = true;
    s_st.backend = sd_open() ? SLOG_SD : SLOG_FLASH;
    if (s_st.backend == SLOG_FLASH) {
        s_next_retry_us = esp_timer_get_time() + SURVEY_SD_RETRY_S * 1000000LL;
    }
    ESP_LOGI(TAG, "session %u started, journal on %s", s_st.session,
             s_st.backend == SLOG_SD ? "SD card" : "internal flash (limited ring)");
}

static void handle_stop(void)
{
    sd_close();
    ring_flush();
    s_running = false;
    s_st.backend = SLOG_OFF;
}

static void logger_task(void *arg)
{
    survey_rec_t r;
    for (;;) {
        bool got = xQueueReceive(s_q, &r, pdMS_TO_TICKS(1000)) == pdTRUE;
        int64_t now = esp_timer_get_time();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (got && r.kind == CMD_START) {
            if (s_running) {
                handle_stop();
            }
            handle_start();
            r.kind = SREC_START;
            r.note[0] = '\0';
        } else if (got && r.kind == CMD_STOP) {
            handle_stop();
            got = false;
        }
        if (got && s_running) {
            r.seq = s_seq++;
            r.session = s_st.session;
            r.uptime_ms = (uint32_t)(now / 1000);
            r.unix_s = clock_unix();
            sanitize_note(r.note);
            if (s_st.backend == SLOG_SD && s_file) {
                sd_add(&r);
            } else {
                ring_add(&r);
            }
            s_st.written++;
        }
        if (s_running) {
            sd_sync_if_due(now);
            if (s_batch_n && now - s_batch_first_us > FLASH_FLUSH_S * 1000000LL) {
                ring_flush();
            }
            // Card back (inserted again / space freed)? New session file on it.
            if (s_st.backend == SLOG_FLASH && now >= s_next_retry_us) {
                s_next_retry_us = now + SURVEY_SD_RETRY_S * 1000000LL;
                if (sd_open()) {
                    ring_flush();
                    s_st.backend = SLOG_SD;
                }
            }
        }
        xSemaphoreGive(s_lock);
    }
}

// ---------------------------------------------------------------- API

esp_err_t survey_log_init(void)
{
    s_q = xQueueCreate(QUEUE_LEN, sizeof(survey_rec_t));
    s_lock = xSemaphoreCreateMutex();
    if (!s_q || !s_lock) {
        return ESP_ERR_NO_MEM;
    }
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "survey");
    if (s_part && config_nvs_rescued()) {
        ESP_LOGW(TAG, "survey partition holds a rescued copy of the settings storage: flash journal off until it is discarded");
        s_part = NULL;
    }
    if (s_part) {
        s_cap = (uint32_t)(s_part->size / REC_SIZE);
        ring_scan();
        ESP_LOGI(TAG, "flash ring: %lu/%lu records", (unsigned long)s_stored, (unsigned long)s_cap);
    } else {
        ESP_LOGW(TAG, "partition 'survey' missing: no journal without an SD card");
    }
    if (xTaskCreate(logger_task, "survey_log", TASK_STACK, NULL, TASK_PRIO, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void send_cmd(uint8_t kind)
{
    survey_rec_t r;
    memset(&r, 0, sizeof(r));
    r.kind = kind;
    r.bat_pct = 0xFF;
    r.rssi_up = 0x7FFF;
    xQueueSend(s_q, &r, pdMS_TO_TICKS(100));
}

void survey_log_start(void)
{
    send_cmd(CMD_START);
}

void survey_log_stop(void)
{
    send_cmd(CMD_STOP);
}

void survey_log_add(const survey_rec_t *r)
{
    if (!s_q || xQueueSend(s_q, r, 0) != pdTRUE) {
        s_st.dropped++;
    }
}

void survey_log_time_synced(void)
{
    survey_rec_t r;
    memset(&r, 0, sizeof(r));
    r.kind = SREC_TIME;
    r.bat_pct = 0xFF;
    r.rssi_up = 0x7FFF;
    survey_log_add(&r);
}

void survey_log_get_status(slog_status_t *out)
{
    sdcard_status_t sd;
    sdcard_get_status(&sd);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.sd_mounted = sd.mounted;
    s_st.sd_total = sd.total_bytes;
    s_st.sd_free = sd.free_bytes;
    s_st.flash_records = s_stored + (uint32_t)s_batch_n;
    s_st.flash_capacity = s_cap;
    *out = s_st;
    xSemaphoreGive(s_lock);
}

// ---------------------------------------------------------------- flash export

typedef struct {
    uint16_t session;
    int64_t  offset;       // unix - uptime_s
} sess_off_t;

static bool read_rec(uint32_t idx, uint8_t raw[REC_SIZE])
{
    if (esp_partition_read(s_part, (size_t)idx * REC_SIZE, raw, REC_SIZE) != ESP_OK) {
        return false;
    }
    uint32_t seq;
    memcpy(&seq, raw, 4);
    uint16_t crc;
    memcpy(&crc, raw + REC_SIZE - 2, 2);
    return seq != SEQ_EMPTY && crc == crc16(raw, REC_SIZE - 2);
}

static void frec_to_rec(const frec_t *f, survey_rec_t *r)
{
    memset(r, 0, sizeof(*r));
    r->seq = f->seq;
    r->session = f->session;
    r->kind = f->kind;
    r->profile = f->profile;
    r->uptime_ms = f->uptime_ms;
    r->unix_s = f->unix_s;
    r->rssi_down = f->rssi_down;
    r->snr_down_q4 = f->snr_down_q4;
    r->rssi_up = f->rssi_up;
    r->snr_up_q4 = f->snr_up_q4;
    r->rtt_ms = f->rtt_ms;
    r->power_dbm = f->power_dbm;
    r->bat_pct = f->bat_pct;
    r->level = f->level;
    r->peer[0] = f->peer[0];
    r->peer[1] = f->peer[1];
}

static int64_t offset_for(const sess_off_t *t, int n, uint16_t session)
{
    for (int i = 0; i < n; i++) {
        if (t[i].session == session) {
            return t[i].offset;
        }
    }
    return 0;
}

static esp_err_t emit(bool json, bool *first, const survey_rec_t *r, int64_t off, slog_out_fn out, void *ctx)
{
    char line[480];   // JSON record with a 64-char UTF-8 note fits comfortably
    size_t n;
    if (!json) {
        n = survey_csv_line(r, off, line, sizeof(line));
    } else {
        uint32_t unix_s = r->unix_s ? r->unix_s : (off ? (uint32_t)(off + r->uptime_ms / 1000) : 0);
        char ts[24];
        fmt_time(unix_s, ts, sizeof(ts));
        n = (size_t)snprintf(line, sizeof(line),
                             "%s{\"time_utc\":\"%s\",\"unix_s\":%lu,\"session\":%u,\"uptime_s\":%.3f,\"kind\":\"%s\","
                             "\"peer\":\"%02X%02X\",\"level\":%u,\"profile\":\"%s\",\"power_dbm\":%d",
                             *first ? "" : ",\n", ts, (unsigned long)unix_s, r->session, r->uptime_ms / 1000.0,
                             kind_name(r->kind), r->peer[0], r->peer[1], r->level, profile_name(r->profile),
                             r->power_dbm);
        if (has_radio(r->kind) && n < sizeof(line)) {
            n += (size_t)snprintf(line + n, sizeof(line) - n, ",\"rssi_down\":%d,\"snr_down\":%.2f",
                                  r->rssi_down, r->snr_down_q4 / 4.0);
            if (r->rssi_up != 0x7FFF && n < sizeof(line)) {
                n += (size_t)snprintf(line + n, sizeof(line) - n, ",\"rssi_up\":%d,\"snr_up\":%.2f",
                                      r->rssi_up, r->snr_up_q4 / 4.0);
            }
            if (r->kind == SREC_PING && n < sizeof(line)) {
                n += (size_t)snprintf(line + n, sizeof(line) - n, ",\"rtt_ms\":%u", r->rtt_ms);
            }
        }
        if (r->bat_pct != 0xFF && n < sizeof(line)) {
            n += (size_t)snprintf(line + n, sizeof(line) - n, ",\"battery_pct\":%u", r->bat_pct);
        }
        if (n < sizeof(line)) {
            n += (size_t)snprintf(line + n, sizeof(line) - n, ",\"note\":\"%s\"}", r->note);
        }
        *first = false;
    }
    if (n >= sizeof(line)) {
        n = sizeof(line) - 1;
    }
    return out(ctx, line, n);
}

esp_err_t survey_log_export_flash(bool json, slog_out_fn out, void *ctx)
{
    if (!s_part) {
        return ESP_ERR_NOT_FOUND;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ring_flush();
    uint32_t count = s_stored, start = (s_wpos + s_cap - s_stored) % s_cap;

    // pass 1: clock offsets per session from SREC_TIME records
    sess_off_t offs[16];
    int noffs = 0;
    uint8_t raw[REC_SIZE];
    for (uint32_t i = 0; i < count; i++) {
        if (!read_rec((start + i) % s_cap, raw)) {
            continue;
        }
        const frec_t *f = (const frec_t *)raw;
        if (f->kind == SREC_TIME && f->unix_s && noffs < 16) {
            offs[noffs].session = f->session;
            offs[noffs].offset = (int64_t)f->unix_s - f->uptime_ms / 1000;
            noffs++;
        }
    }
    // pass 2: output; NOTE chunks are appended to the preceding MARK
    esp_err_t err = ESP_OK;
    char hdr[160];
    if (json) {
        err = out(ctx, "[\n", 2);
    } else {
        size_t n = survey_csv_header(hdr, sizeof(hdr));
        err = out(ctx, hdr, n);
    }
    bool first = true, pending = false;
    survey_rec_t r;
    for (uint32_t i = 0; i < count && err == ESP_OK; i++) {
        if (!read_rec((start + i) % s_cap, raw)) {
            continue;
        }
        if (raw[6] == SREC_NOTE) {
            const fnote_t *nt = (const fnote_t *)raw;
            if (pending && nt->seq == r.seq) {
                size_t have = strlen(r.note), add = nt->len;
                if (have + add > SURVEY_NOTE_MAX) {
                    add = SURVEY_NOTE_MAX - have;
                }
                memcpy(r.note + have, nt->text, add);
                r.note[have + add] = '\0';
            }
            continue;
        }
        if (pending) {
            err = emit(json, &first, &r, offset_for(offs, noffs, r.session), out, ctx);
        }
        frec_to_rec((const frec_t *)raw, &r);
        pending = true;
    }
    if (pending && err == ESP_OK) {
        err = emit(json, &first, &r, offset_for(offs, noffs, r.session), out, ctx);
    }
    if (json && err == ESP_OK) {
        err = out(ctx, "\n]\n", 3);
    }
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t survey_log_clear_flash(void)
{
    if (!s_part) {
        return ESP_ERR_NOT_FOUND;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_batch_n = 0;
    esp_err_t err = esp_partition_erase_range(s_part, 0, s_part->size);
    s_wpos = 0;
    s_stored = 0;
    xSemaphoreGive(s_lock);
    return err;
}
