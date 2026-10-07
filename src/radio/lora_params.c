#include "lora_params.h"

#include <string.h>
#include <strings.h>

static const uint32_t s_bw_hz[LORA_BW_COUNT] = {
    7800, 10400, 15600, 20800, 31250, 41700, 62500, 125000, 250000, 500000,
};

static const char *const s_profile_names[LORA_PROFILE_COUNT] = {
    "FAST", "BALANCED", "RANGE", "CUSTOM",
};

uint32_t lora_bw_hz(uint8_t bw)
{
    return bw < LORA_BW_COUNT ? s_bw_hz[bw] : 0;
}

int lora_bw_from_hz(uint32_t hz)
{
    for (int i = 0; i < LORA_BW_COUNT; i++) {
        if (s_bw_hz[i] == hz) {
            return i;
        }
    }
    return -1;
}

const char *lora_profile_name(lora_profile_t p)
{
    return p < LORA_PROFILE_COUNT ? s_profile_names[p] : "?";
}

int lora_profile_from_name(const char *s)
{
    for (int i = 0; s && i < LORA_PROFILE_COUNT; i++) {
        if (strcasecmp(s, s_profile_names[i]) == 0) {
            return i;
        }
    }
    return -1;
}

// Presets chosen by airtime (255 B frame, CR 4/5, preamble 8):
//   FAST     SF7/500 kHz : raw 21.9 kbit/s, 100 ms
//   BALANCED SF8/250 kHz : raw 6.25 kbit/s, 354 ms
//   RANGE    SF10/125 kHz: raw 0.98 kbit/s, 2.3 s
void lora_profile_apply(lora_profile_t p, lora_params_t *io)
{
    switch (p) {
    case LORA_PROFILE_FAST:
        io->sf = 7;  io->bw = LORA_BW_500K; io->cr = 5; io->preamble = LORA_DEFAULT_PREAMBLE;
        break;
    case LORA_PROFILE_BALANCED:
        io->sf = 8;  io->bw = LORA_BW_250K; io->cr = 5; io->preamble = LORA_DEFAULT_PREAMBLE;
        break;
    case LORA_PROFILE_RANGE:
        io->sf = 10; io->bw = LORA_BW_125K; io->cr = 5; io->preamble = LORA_DEFAULT_PREAMBLE;
        break;
    default:
        break; // CUSTOM: keep user values
    }
}

const char *lora_params_validate(const lora_params_t *p)
{
    if (p->freq_hz < LORA_FREQ_MIN_HZ || p->freq_hz > LORA_FREQ_MAX_HZ) {
        return "frequency out of SX1278 range 410–525 MHz";
    }
    if (p->sf < 7 || p->sf > 12) {
        return "SF must be 7..12";
    }
    // Narrow bandwidths need a TCXO; this board has a plain crystal.
    if (p->bw < LORA_BW_62K5 || p->bw >= LORA_BW_COUNT) {
        return "bandwidth must be 62.5, 125, 250 or 500 kHz";
    }
    if (p->cr < 5 || p->cr > 8) {
        return "coding rate must be 4/5..4/8";
    }
    if (p->preamble < 6) {
        return "preamble must be >= 6 symbols";
    }
    if (p->high_power) {
        if (p->power_dbm != LORA_POWER_HIGH_DBM) {
            return "high power mode is +20 dBm only";
        }
    } else if (p->power_dbm < LORA_POWER_MIN_DBM || p->power_dbm > LORA_POWER_MAX_DBM) {
        return "power must be 2..17 dBm (20 dBm needs high power mode)";
    }
    return NULL;
}

static uint64_t symbol_time_ns(const lora_params_t *p)
{
    return ((uint64_t)1000000000ULL << p->sf) / lora_bw_hz(p->bw);
}

bool lora_ldro_required(const lora_params_t *p)
{
    return symbol_time_ns(p) > 16000000ULL;
}

uint32_t lora_raw_bitrate_bps(const lora_params_t *p)
{
    // Rb = SF * BW / 2^SF * 4 / CR
    uint64_t num = (uint64_t)p->sf * lora_bw_hz(p->bw) * 4;
    uint64_t den = ((uint64_t)1 << p->sf) * p->cr;
    return (uint32_t)(num / den);
}

uint32_t lora_airtime_us(const lora_params_t *p, uint16_t payload_len)
{
    // Semtech AN1200.13; explicit header (IH=0), payload CRC on.
    const int de = lora_ldro_required(p) ? 1 : 0;
    const int sf = p->sf;
    int num = 8 * payload_len - 4 * sf + 28 + 16;
    int den = 4 * (sf - 2 * de);
    int ceil_div = num > 0 ? (num + den - 1) / den : 0;
    int payload_symb = 8 + ceil_div * p->cr;

    uint64_t tsym = symbol_time_ns(p);
    uint64_t t_pre = (uint64_t)(p->preamble * 4 + 17) * tsym / 4; // (n + 4.25) * Tsym
    uint64_t t_pay = (uint64_t)payload_symb * tsym;
    return (uint32_t)((t_pre + t_pay) / 1000);
}
