/**
 * @file cli.h
 * @brief Serial console, replacing the sketch's handleSerialCli().
 *
 * Commands keep their Arduino build spellings: `name`, `name <text>`, `forget`,
 * `info`.
 */
#pragma once

#include <stddef.h>

typedef struct {
    /** Current Bluetooth name (app-owned buffer). */
    char *bt_name;
    size_t bt_name_len;

    /** Apply a new, already-validated name. */
    void (*on_rename)(const char *name);
    /** Drop the remembered peer. */
    void (*on_forget)(void);
    /** Print the `info` dump. */
    void (*on_info)(void);
} cli_hooks_t;

/** Start the console task. */
void cli_start(const cli_hooks_t *hooks);
