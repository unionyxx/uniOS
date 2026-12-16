#pragma once
#include <stdbool.h>
#include <stdint.h>

bool ahci_signature_requires_immediate_skip(uint32_t signature);
void ahci_init();

#ifdef DEBUG
// Deterministic register-level hook for the engine-stop ordering ktest.
bool ahci_test_stop_engine(uint32_t *cmd);
#endif
