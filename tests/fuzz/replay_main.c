/* Without libFuzzer (FORGE_FUZZ_REPLAY), replay each file argument through
 * the fuzz target once, so the harness builds and runs with any compiler. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int main(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
        FILE *file = fopen(argv[i], "rb");
        if (!file) { perror(argv[i]); return 1; }
        uint8_t *data = NULL;
        size_t size = 0, capacity = 0, n;
        do {
            if (size == capacity) {
                capacity = capacity ? capacity * 2 : 4096;
                uint8_t *grown = realloc(data, capacity);
                if (!grown) { fclose(file); free(data); return 1; }
                data = grown;
            }
            n = fread(data + size, 1, capacity - size, file);
            size += n;
        } while (n);
        int failed = ferror(file);
        fclose(file);
        if (failed) { perror(argv[i]); free(data); return 1; }
        LLVMFuzzerTestOneInput(data, size);
        free(data);
        printf("replayed %s (%zu bytes)\n", argv[i], size);
    }
    return 0;
}
