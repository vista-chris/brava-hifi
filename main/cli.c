/**
 * @file cli.c
 * @brief Line-oriented serial console on the IDF stdio console (UART0).
 *
 * Reading through stdin rather than installing a UART driver keeps the normal
 * esp_log output path intact; the console VFS already owns the port.
 */

#include "cli.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "cli";

#define LINE_MAX_LEN 96
#define CLI_PROMPT   "brava> "

static cli_hooks_t s_hooks;

static bool printable_ascii(const char *s)
{
    for (; *s != '\0'; s++) {
        if ((unsigned char)*s < 0x20 || (unsigned char)*s > 0x7E) {
            return false;
        }
    }
    return true;
}

static void handle_line(char *line)
{
    /* Trim trailing CR/spaces. */
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' ')) {
        line[--len] = '\0';
    }
    if (len == 0) {
        return;
    }

    if (strcmp(line, "name") == 0) {
        printf("name: %s\n", s_hooks.bt_name != NULL ? s_hooks.bt_name : "(unset)");
        return;
    }

    if (strncmp(line, "name ", 5) == 0) {
        char *value = line + 5;
        while (*value == ' ') {
            value++;
        }
        if (*value == '\0') {
            printf("usage: name <text>\n");
            return;
        }
        if (strlen(value) > s_hooks.bt_name_len || !printable_ascii(value)) {
            printf("rejected: use up to %u printable ASCII characters\n",
                   (unsigned)s_hooks.bt_name_len);
            return;
        }
        if (s_hooks.on_rename != NULL) {
            s_hooks.on_rename(value);
        }
        printf("name set to \"%s\"\n", value);
        return;
    }

    if (strcmp(line, "forget") == 0) {
        if (s_hooks.on_forget != NULL) {
            s_hooks.on_forget();
        }
        printf("remembered peer dropped\n");
        return;
    }

    if (strcmp(line, "info") == 0) {
        if (s_hooks.on_info != NULL) {
            s_hooks.on_info();
        }
        return;
    }

    if (strcmp(line, "help") == 0) {
        printf("commands: name | name <text> | forget | info\n");
        return;
    }

    printf("unknown command: %s (try help)\n", line);
}

static void cli_task(void *arg)
{
    (void)arg;
    char line[LINE_MAX_LEN];
    size_t used = 0;

    printf("\n%s", CLI_PROMPT);
    fflush(stdout);

    for (;;) {
        int c = fgetc(stdin);
        if (c == EOF) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        if (c == '\r' || c == '\n') {
            line[used] = '\0';
            printf("\n");
            handle_line(line);
            used = 0;
            printf("%s", CLI_PROMPT);
            fflush(stdout);
        } else if (c == 0x08 || c == 0x7F) {
            if (used > 0) {
                used--;
                printf("\b \b");
                fflush(stdout);
            }
        } else if (used < sizeof(line) - 1) {
            line[used++] = (char)c;
            fputc(c, stdout);
            fflush(stdout);
        }
    }
}

void cli_start(const cli_hooks_t *hooks)
{
    if (hooks != NULL) {
        s_hooks = *hooks;
    }
    if (xTaskCreate(cli_task, "cli", 4096, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "could not start the console task");
    }
}
