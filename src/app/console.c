#include "console.h"

#include <stdio.h>
#include <string.h>

#include "app/config.h"
#include "app/version.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "web/web.h"

static const char *TAG = "console";

#define CONSOLE_UART      UART_NUM_0
#define CONSOLE_LINE_MAX  100

static bool printable(const char *s)
{
    for (; *s; s++) {
        if (*s < 0x20 || *s > 0x7E) {
            return false;
        }
    }
    return true;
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

static void cmd_id(void)
{
    app_config_t c;
    config_get(&c);
    printf("\nOK %s %s, device ID %s, role %s, AP %s, web password %s\n", FW_NAME, FW_VERSION,
           config_device_id(), c.role == ROLE_SERVER ? "SERVER" : "CLIENT", c.ap_ssid,
           c.web_pass_is_default ? "generated" : "set by user");
    memset(&c, 0, sizeof(c));
}

static void handle(char *line)
{
    if (line[0] == '\0') {
        return;
    }
    if (strcmp(line, "help") == 0) {
        printf("\nOK commands: help | pass show | pass set <new> | appass set <new> | id | reboot\n");
    } else if (strcmp(line, "pass show") == 0) {
        cmd_pass_show();
    } else if (strncmp(line, "pass set ", 9) == 0) {
        cmd_pass_set(line + 9);
    } else if (strncmp(line, "appass set ", 11) == 0) {
        cmd_appass_set(line + 11);
    } else if (strcmp(line, "id") == 0) {
        cmd_id();
    } else if (strcmp(line, "reboot") == 0) {
        printf("\nOK rebooting\n");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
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
    if (xTaskCreate(console_task, "console", 3584, NULL, 2, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
