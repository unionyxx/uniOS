#pragma once

#include <stdint.h>

struct VNode;

void pty_init_ops();
uint32_t pty_slot_count();
bool pty_slot_in_use(uint32_t id);
[[nodiscard]] VNode *pty_create_master();
[[nodiscard]] VNode *pty_open_slave(uint32_t id);
[[nodiscard]] VNode *pty_open_controlling();
