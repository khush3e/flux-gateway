#include "../src/buffer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

int main(void) {
    printf("[test_buffer] Starting tests...\n");

    buffer_t *buf = buffer_create(4, 16);
    assert(buf != NULL);
    assert(buffer_available_data(buf) == 0);
    assert(buffer_available_space(buf) == 16);

    // Write 3 bytes
    size_t w = buffer_write(buf, "ABC", 3);
    assert(w == 3);
    assert(buffer_available_data(buf) == 3);

    // Read 2 bytes
    char out[10] = {0};
    size_t r = buffer_read(buf, out, 2);
    assert(r == 2);
    assert(memcmp(out, "AB", 2) == 0);
    assert(buffer_available_data(buf) == 1);

    // Write 5 bytes. This will force a resize since current capacity is 4.
    // It currently has 1 byte ('C'). 'C' + 5 = 6 bytes.
    w = buffer_write(buf, "DEFGH", 5);
    assert(w == 5);
    assert(buffer_available_data(buf) == 6);

    r = buffer_read(buf, out, 6);
    assert(r == 6);
    assert(memcmp(out, "CDEFGH", 6) == 0);
    assert(buffer_available_data(buf) == 0);

    // Try to exceed max capacity (16)
    w = buffer_write(buf, "0123456789ABCDEFXXX", 20);
    assert(w == 16); // Should only write 16 bytes
    assert(buffer_available_data(buf) == 16);
    assert(buffer_available_space(buf) == 0);

    buffer_free(buf);
    printf("[test_buffer] All tests passed!\n");
    return 0;
}
