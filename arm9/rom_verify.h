#pragma once
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "sha256.h"

static bool VerifyRom(FILE *file, const char *expected, void (*progress)(unsigned))
{
    if (!expected || strlen(expected) != 64) return false;
    static const char hex[] = "0123456789abcdef";
    uint8_t bytes[1024], digest[32];
    Sha256Context hash;
    sha256_init(&hash);
    size_t count;
    unsigned total = 0;
    while ((count = fread(bytes, 1, sizeof bytes, file)) != 0) {
        sha256_update(&hash, bytes, count);
        total += (unsigned)count;
        if (progress) progress(total);
    }
    if (ferror(file) || fseek(file, 0, SEEK_SET)) return false;
    sha256_final(&hash, digest);
    for (unsigned i = 0; i < sizeof digest; ++i) {
        if (expected[2 * i] != hex[digest[i] >> 4] ||
            expected[2 * i + 1] != hex[digest[i] & 15u])
            return false;
    }
    return true;
}
