#include <assert.h>
#include <stdio.h>
#include "../arm9/rom_verify.h"

static unsigned updates;
static void progress(unsigned bytes)
{
    const unsigned expected[] = {1024, 2048, 2051};
    assert(updates < 3 && expected[updates++] == bytes);
}

int main(void)
{
    FILE *file = tmpfile();
    uint8_t data[2051] = {0}, digest[32];
    char expected[65];
    Sha256Context hash;
    sha256_init(&hash);
    sha256_update(&hash, data, sizeof data);
    sha256_final(&hash, digest);
    for (unsigned i = 0; i < sizeof digest; ++i)
        snprintf(expected + 2 * i, 3, "%02x", digest[i]);
    assert(file && fwrite(data, 1, sizeof data, file) == sizeof data);
    rewind(file);
    assert(VerifyRom(file, expected, NULL) && ftell(file) == 0);
    assert(VerifyRom(file, expected, progress) && ftell(file) == 0 && updates == 3);
    updates = 0;
    expected[0] = expected[0] == '0' ? '1' : '0';
    assert(!VerifyRom(file, expected, progress) && ftell(file) == 0 && updates == 3);
    assert(!VerifyRom(file, NULL, NULL));
    fclose(file);
    puts("Optional ROM verification progress, rewind and mismatch passed");
}
