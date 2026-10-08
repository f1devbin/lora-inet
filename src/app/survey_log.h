#pragma once
// Coverage survey journal.
//
// Primary medium: microSD (FAT32), one CSV file per session in /sd/survey/
// (survey_YYYYMMDD_HHMMSS.csv, or survey_sNNNN.csv while the time is unknown). Buffered writes,
// fflush + fsync every SURVEY_SD_SYNC_S, so a power cut loses at most the last few points.
// Fallback: a ring of 32-byte records in the internal flash partition "survey" (128 KB =
// 4096 records, oldest overwritten), written in batches of 16 records to limit wear. A write
// error or a full card switches to the flash ring without stopping the survey; the card is
// retried every SURVEY_SD_RETRY_S.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define SURVEY_SD_DIR        "/sd/survey"
#define SURVEY_SD_SYNC_S     5
#define SURVEY_SD_RETRY_S    30
#define SURVEY_SD_MIN_FREE   (1024 * 1024)
#define SURVEY_FLASH_BATCH   16
#define SURVEY_NOTE_MAX      64

typedef enum {
    SREC_PING = 1,     // CLIENT: PONG received (both directions measured)
    SREC_LOST = 2,     // CLIENT: no PONG
    SREC_SKIP = 3,     // CLIENT: PING not sent (duty-cycle limit)
    SREC_MARK = 4,     // point marked in the web UI (note follows)
    SREC_TIME = 5,     // clock set from the browser: unix_s <-> uptime_ms of this session
    SREC_RX   = 6,     // SERVER: survey PING received from a client
    SREC_NOTE = 7,     // continuation: note text (flash ring only)
    SREC_START = 8,    // session start
} srec_kind_t;

typedef struct {
    uint32_t seq;
    uint16_t session;
    uint8_t  kind;
    uint8_t  profile;      // lora_profile_t
    uint32_t uptime_ms;
    uint32_t unix_s;       // 0 = clock not set yet
    int16_t  rssi_down;    // how this device heard the peer
    int8_t   snr_down_q4;
    int16_t  rssi_up;      // how the peer heard this device
    int8_t   snr_up_q4;
    uint16_t rtt_ms;
    int8_t   power_dbm;
    uint8_t  bat_pct;      // 0xFF = unknown / USB
    uint8_t  level;        // 0..5
    uint8_t  peer[2];      // last two bytes of the peer's device ID
    char     note[SURVEY_NOTE_MAX + 1];
} survey_rec_t;

typedef enum {
    SLOG_OFF = 0,          // survey not running
    SLOG_SD,
    SLOG_FLASH,
} slog_backend_t;

typedef struct {
    slog_backend_t backend;
    bool     sd_mounted;
    bool     sd_error;            // last SD problem (write error / full) -> flash fallback
    char     sd_file[48];         // current file name (without directory)
    uint64_t sd_total;
    uint64_t sd_free;
    uint32_t flash_records;       // records stored in the ring
    uint32_t flash_capacity;
    uint32_t written;             // records written this boot
    uint32_t dropped;             // queue full / write errors
    uint16_t session;
} slog_status_t;

esp_err_t survey_log_init(void);
// Opens a new session (new file on SD). Called when the survey starts.
void      survey_log_start(void);
void      survey_log_stop(void);          // flushes and closes
// Queues a record (non-blocking, any task / radio callback). seq, session, uptime and
// unix time are filled in by the logger.
void      survey_log_add(const survey_rec_t *r);
void      survey_log_get_status(slog_status_t *out);
// Records the browser time: sets the clock and writes an SREC_TIME record.
void      survey_log_time_synced(void);

// Export of the flash ring (oldest first). out() is called with chunks of text.
typedef esp_err_t (*slog_out_fn)(void *ctx, const char *s, size_t n);
esp_err_t survey_log_export_flash(bool json, slog_out_fn out, void *ctx);
esp_err_t survey_log_clear_flash(void);

// CSV helpers shared with the SD backend.
size_t    survey_csv_header(char *buf, size_t n);
size_t    survey_csv_line(const survey_rec_t *r, int64_t unix_offset_s, char *buf, size_t n);
