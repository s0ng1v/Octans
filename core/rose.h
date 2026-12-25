#ifndef OCTANS_ROSE_H
#define OCTANS_ROSE_H

#include <stddef.h>
#include <stdint.h>

/* Windows Classic Bluetooth only. Keep this separate from the HID Rose mice. */
typedef struct octans_rose_levels {
    int8_t left, right, box, level;
} octans_rose_levels_t;

int octans_rose_service(const wchar_t *instance);
int octans_rose_decode(const uint8_t *bytes, size_t count, octans_rose_levels_t *levels);
int octans_rose_query(uint64_t address, octans_rose_levels_t *levels);

#endif
