#ifndef CLAW_TEST_UTIL_H
#define CLAW_TEST_UTIL_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TEST_ASSERT(cond)                                                     \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            exit(1);                                                          \
        }                                                                     \
    } while (0)

static inline void test_make_tmpdir(char *buf, size_t len) {
    snprintf(buf, len, "/tmp/iot-claw-test-XXXXXX");
    TEST_ASSERT(mkdtemp(buf) != NULL);
}

static inline void test_remove_tree(const char *path) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", path);
    (void)system(cmd);
}

static inline void test_write_file(const char *path, const char *content) {
    FILE *f = fopen(path, "wb");
    TEST_ASSERT(f != NULL);
    size_t len = strlen(content);
    TEST_ASSERT(fwrite(content, 1, len, f) == len);
    TEST_ASSERT(fclose(f) == 0);
}

#endif
