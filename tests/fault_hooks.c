/* Linked only into the fault-test binary with GNU ld --wrap. */
#include "extension/skills.h"
#include "provider/provider.h"
#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>

int __real_provider_chat_stream_async(struct provider *, const cJSON *, const cJSON *,
                                      provider_delta_fn, provider_done_fn, void *);
int __wrap_provider_chat_stream_async(struct provider *p, const cJSON *messages, const cJSON *tools,
                                      provider_delta_fn delta, provider_done_fn done, void *ud) {
    static int failed;
    if (getenv("TEST_FAIL_SEND") && !failed++) return -1;
    return __real_provider_chat_stream_async(p, messages, tools, delta, done, ud);
}

char *__real_skills_build_prompt(const struct skills *);
char *__wrap_skills_build_prompt(const struct skills *skills) {
    static int builds;
    if (getenv("TEST_FAIL_REFRESH") && ++builds == 2) return NULL;
    return __real_skills_build_prompt(skills);
}

int __real_fsync(int);
int __wrap_fsync(int fd) {
    static int files, dirs;
    struct stat st;
    if (getenv("TEST_FAIL_SYNC") && fstat(fd, &st) == 0) {
        /* First history append succeeds. Fail the first compact file flush,
         * then the directory flush after the successful second compact. */
        if (S_ISDIR(st.st_mode) ? ++dirs == 1 : ++files == 2) {
            errno = EIO;
            return -1;
        }
    }
    return __real_fsync(fd);
}
