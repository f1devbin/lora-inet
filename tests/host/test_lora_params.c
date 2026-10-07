// Host unit test: LoRa airtime / bitrate math against Semtech AN1200.13 reference values.
#include <stdio.h>

#include "radio/lora_params.h"

static int s_failed;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
            s_failed++;                                                          \
        }                                                                        \
    } while (0)

int main(void)
{
    lora_params_t p = { .freq_hz = 434300000, .sync_word = 0x37, .power_dbm = 10 };

    lora_profile_apply(LORA_PROFILE_FAST, &p);
    CHECK(lora_params_validate(&p) == NULL);
    CHECK(lora_raw_bitrate_bps(&p) == 21875);
    CHECK(lora_airtime_us(&p, 255) == 99904);
    CHECK(lora_airtime_us(&p, 40) == 20544);

    lora_profile_apply(LORA_PROFILE_BALANCED, &p);
    CHECK(lora_raw_bitrate_bps(&p) == 6250);
    CHECK(lora_airtime_us(&p, 255) == 353536);

    lora_profile_apply(LORA_PROFILE_RANGE, &p);
    CHECK(lora_raw_bitrate_bps(&p) == 976);
    CHECK(lora_airtime_us(&p, 255) == 2295808);
    CHECK(!lora_ldro_required(&p));

    p.sf = 12;                       // SF12/125: symbol 32.8 ms -> LDRO
    CHECK(lora_ldro_required(&p));

    p.power_dbm = 18;                // above normal range
    CHECK(lora_params_validate(&p) != NULL);
    p.high_power = true;
    p.power_dbm = 20;
    CHECK(lora_params_validate(&p) == NULL);

    printf(s_failed ? "FAILED: %d check(s)\n" : "all lora_params tests passed\n", s_failed);
    return s_failed ? 1 : 0;
}
