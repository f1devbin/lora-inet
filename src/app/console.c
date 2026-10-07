#include "console.h"

#include <stdio.h>
#include <string.h>

#include "app/config.h"
#include "app/recovery.h"
#include "app/safe_apply.h"
#include "app/version.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "net/net_plan.h"
#include "net/wifi_mgr.h"
#include "web/web.h"

static const char *TAG = "console";

#define CONSOLE_UART      UART_NUM_0
#define CONSOLE_LINE_MAX  100

static const char *role_name(uint8_t r)
{
    return r == ROLE_SERVER ? "SERVER" : "CLIENT";
}

static bool printable(const char *s)
{
    for (; *s; s++) {
        if (*s < 0x20 || *s > 0x7E) {
            return false;
        }
    }
    return true;
}

static void reboot_soon(void)
{
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
}

static void cmd_pass_show(void)
{
    app_config_t c;
    config_get(&c);
    bool web_default = c.web_pass_is_default;
    bool ap_default = c.default_pass[0] && strcmp(c.ap_pass, c.default_pass) == 0;
    if (c.default_pass[0] && (web_default || ap_default)) {
        printf("\nOK generated password: %s (used by: %s%s%s)\n", c.default_pass,
               web_default ? "web UI" : "", web_default && ap_default ? ", " : "",
               ap_default ? "Wi-Fi AP" : "");
    } else {
        printf("\nERROR the generated password is no longer in use; set a new one with 'pass set <new>'\n");
    }
    memset(&c, 0, sizeof(c));
}

static void cmd_pass_set(const char *pw)
{
    size_t n = strlen(pw);
    if (n < CFG_PASS_MIN || n > CFG_PASS_MAX || !printable(pw)) {
        printf("\nERROR web password must be 8..64 printable ASCII characters\n");
        return;
    }
    if (config_set_web_password(pw) != ESP_OK) {
        printf("\nERROR saving the password failed\n");
        return;
    }
    web_logout_all();
    ESP_LOGW(TAG, "web password changed from the serial console");
    printf("\nOK web password changed (all web sessions logged out)\n");
}

static void cmd_appass_show(void)
{
    if (recovery_active()) {
        printf("\nOK recovery mode: AP password %s (%lu s left)\n", recovery_password(),
               (unsigned long)recovery_remaining_s());
        return;
    }
    app_config_t c;
    config_get(&c);
    printf("\nOK AP %s password %s\n", c.ap_ssid, c.ap_pass);
    memset(&c, 0, sizeof(c));
}

static void cmd_appass_set(const char *pw)
{
    size_t n = strlen(pw);
    if (n < CFG_PASS_MIN || n > 63 || !printable(pw)) {
        printf("\nERROR AP password must be 8..63 printable ASCII characters\n");
        return;
    }
    app_config_t c;
    config_get(&c);
    strlcpy(c.ap_pass, pw, sizeof(c.ap_pass));
    esp_err_t err = config_update(&c);
    memset(&c, 0, sizeof(c));
    if (err != ESP_OK) {
        printf("\nERROR saving the AP password failed\n");
        return;
    }
    ESP_LOGW(TAG, "AP password changed from the serial console");
    printf("\nOK AP password changed, applied after reboot\n");
}

static void cmd_role_set(const char *arg)
{
    uint8_t role;
    if (strcmp(arg, "server") == 0) {
        role = ROLE_SERVER;
    } else if (strcmp(arg, "client") == 0) {
        role = ROLE_CLIENT;
    } else {
        printf("\nERROR use 'role set server' or 'role set client'\n");
        return;
    }
    app_config_t c;
    config_get(&c);
    c.role = role;
    c.ap_mgmt_off = false;   // the console path never leaves the board without its AP
    esp_err_t err = config_update(&c);
    memset(&c, 0, sizeof(c));
    if (err != ESP_OK) {
        printf("\nERROR saving failed\n");
        return;
    }
    printf("\nOK role %s, rebooting (management AP stays on: http://" NET_MGMT_IP_STR "/)\n", role_name(role));
    reboot_soon();
}

static void cmd_ap_show(void)
{
    app_config_t c;
    config_get(&c);
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    printf("\nOK AP %s, %s, web http://" NET_MGMT_IP_STR "/, channel %u, max clients %u, clients now %u%s\n",
           c.ap_ssid, w.ap_on ? "on" : "OFF", w.ap_channel, c.ap_max_conn, w.ap_clients,
           recovery_active() ? ", RECOVERY password active" : "");
    memset(&c, 0, sizeof(c));
}

static void cmd_config_show(void)
{
    app_config_t c;
    config_get(&c);
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    uint32_t left = 0;
    bool pending = safe_apply_pending(&left);
    printf("\nOK config: name %s, role %s, AP %s (%s, ch %u), uplink %s (%s)\n", c.name, role_name(c.role),
           c.ap_ssid, c.ap_mgmt_off ? "off by setting" : "on", c.ap_channel,
           c.sta_ssid[0] ? c.sta_ssid : "-", c.sta_pass[0] ? "password set" : "no password");
    printf("   lora %s %.3f MHz SF%u BW%lu CR4/%u %d dBm%s, duty %u, net key %s, setup %s\n",
           lora_profile_name(c.lora_profile), c.lora.freq_hz / 1e6, c.lora.sf,
           (unsigned long)lora_bw_hz(c.lora.bw), c.lora.cr, c.lora.power_dbm, c.lora.high_power ? " HIGH" : "",
           c.duty_limit, c.net_key_set ? "set" : "not set", c.setup_done ? "done" : "pending");
    printf("   web password %s, changes %s%s, last known good %s\n",
           c.web_pass_is_default ? "generated" : "set by user", pending ? "PENDING confirmation" : "confirmed",
           pending ? "" : "", safe_apply_has_lkg() ? "stored" : "none");
    if (pending) {
        printf("   rollback in %lu s unless confirmed ('config confirm')\n", (unsigned long)left);
    }
    memset(&c, 0, sizeof(c));
}

static void handle(char *line)
{
    if (line[0] == '\0') {
        return;
    }
    if (strcmp(line, "help") == 0) {
        printf("\nOK commands: id | role show | role set <server|client> | ap show | appass show | "
               "appass set <new> | pass show | pass set <new> | config show | config confirm | "
               "config rollback | factory-reset confirm | reboot\n");
    } else if (strcmp(line, "id") == 0) {
        app_config_t c;
        config_get(&c);
        printf("\nOK %s %s, device ID %s, role %s, AP %s, web password %s%s\n", FW_NAME, FW_VERSION,
               config_device_id(), role_name(c.role), c.ap_ssid,
               c.web_pass_is_default ? "generated" : "set by user", recovery_active() ? ", RECOVERY MODE" : "");
        memset(&c, 0, sizeof(c));
    } else if (strcmp(line, "role show") == 0) {
        app_config_t c;
        config_get(&c);
        printf("\nOK role %s\n", role_name(c.role));
        memset(&c, 0, sizeof(c));
    } else if (strncmp(line, "role set ", 9) == 0) {
        cmd_role_set(line + 9);
    } else if (strcmp(line, "ap show") == 0) {
        cmd_ap_show();
    } else if (strcmp(line, "appass show") == 0) {
        cmd_appass_show();
    } else if (strncmp(line, "appass set ", 11) == 0) {
        cmd_appass_set(line + 11);
    } else if (strcmp(line, "pass show") == 0) {
        cmd_pass_show();
    } else if (strncmp(line, "pass set ", 9) == 0) {
        cmd_pass_set(line + 9);
    } else if (strcmp(line, "config show") == 0) {
        cmd_config_show();
    } else if (strcmp(line, "config confirm") == 0) {
        printf(safe_apply_confirm() == ESP_OK ? "\nOK changes confirmed\n" : "\nERROR nothing pending\n");
    } else if (strcmp(line, "config rollback") == 0) {
        if (!safe_apply_has_lkg()) {
            printf("\nERROR no last known good settings stored\n");
            return;
        }
        printf("\nOK rolling back to last known good settings, rebooting\n");
        fflush(stdout);
        esp_err_t err = safe_apply_rollback("requested from the serial console");
        printf("\nERROR rollback failed: %s\n", err == ESP_ERR_NOT_FOUND ? "no last known good settings stored"
                                                                         : esp_err_to_name(err));
    } else if (strcmp(line, "factory-reset confirm") == 0) {
        printf(config_factory_reset() == ESP_OK ? "\nOK factory reset, rebooting\n" : "\nERROR erase failed\n");
        reboot_soon();
    } else if (strcmp(line, "factory-reset") == 0) {
        printf("\nERROR type 'factory-reset confirm' to erase all settings\n");
    } else if (strcmp(line, "reboot") == 0) {
        printf("\nOK rebooting\n");
        reboot_soon();
    } else {
        // Do not echo the line: it may contain a mistyped password.
        printf("\nERROR unknown command, type 'help'\n");
    }
    fflush(stdout);
}

static void console_task(void *arg)
{
    char line[CONSOLE_LINE_MAX + 1];
    size_t len = 0;
    bool overflow = false;
    for (;;) {
        uint8_t ch;
        if (uart_read_bytes(CONSOLE_UART, &ch, 1, portMAX_DELAY) != 1) {
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            line[len] = '\0';
            if (overflow) {
                printf("\nERROR line too long\n");
            } else {
                handle(line);
            }
            memset(line, 0, sizeof(line));
            len = 0;
            overflow = false;
        } else if (ch == 0x08 || ch == 0x7F) {   // backspace
            if (len) {
                len--;
            }
        } else if (ch >= 0x20 && ch < 0x7F) {
            if (len < CONSOLE_LINE_MAX) {
                line[len++] = (char)ch;
            } else {
                overflow = true;
            }
        }
    }
}

esp_err_t console_start(void)
{
    // RX via the UART driver; log output keeps using the default console path on the same UART.
    esp_err_t err = uart_driver_install(CONSOLE_UART, 256, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart driver install failed: %s", esp_err_to_name(err));
        return err;
    }
    if (xTaskCreate(console_task, "console", 4096, NULL, 2, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
