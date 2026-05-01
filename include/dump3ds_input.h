// SPDX-License-Identifier: Apache-2.0
#ifndef DUMP3DS_INPUT_H
#define DUMP3DS_INPUT_H

#include <stdbool.h>

#define DUMP3DS_INPUT_NONE        0
#define DUMP3DS_INPUT_A           1
#define DUMP3DS_INPUT_START       2
#define DUMP3DS_INPUT_POWER       3

void dump3ds_abort_monitor_reset(void);
bool dump3ds_abort_requested(void);
int dump3ds_wait_for_a_start_or_power(void);
int dump3ds_reboot_requested(void);
void dump3ds_reboot_request_clear(void);

#endif
