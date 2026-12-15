#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "claw.h"
#include "utils/mongoose.h"

static void usage(const char *prog, FILE *out) {
    fprintf(out,
            "iot-claw - lightweight PicoClaw-style IoT assistant\n"
            "Usage: %s [OPTIONS]\n"
            "  -c PATH   - config file, default: './config.json'\n"
            "  -w DIR    - workspace directory, default: './workspace' or config value\n"
            "  -s KEY    - session key, default: 'tui' or config value\n"
            "  -v LEVEL  - debug level, 0..4, default: %d\n"
            "  -h        - show this help\n",
            prog, MG_LL_INFO);
}

int main(int argc, char *argv[]) {
    struct claw_option opts;
    memset(&opts, 0, sizeof(opts));
    opts.config_path = "./config.json";
    opts.debug_level = MG_LL_INFO;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0) {
            usage(argv[0], stdout);
            return 0;
        } else if (strcmp(argv[i], "-c") == 0) {
            if (++i >= argc) {
                usage(argv[0], stderr);
                return 1;
            }
            opts.config_path = argv[i];
        } else if (strcmp(argv[i], "-w") == 0) {
            if (++i >= argc) {
                usage(argv[0], stderr);
                return 1;
            }
            opts.workspace = argv[i];
        } else if (strcmp(argv[i], "-s") == 0) {
            if (++i >= argc) {
                usage(argv[0], stderr);
                return 1;
            }
            opts.session = argv[i];
        } else if (strcmp(argv[i], "-v") == 0) {
            if (++i >= argc) {
                usage(argv[0], stderr);
                return 1;
            }
            opts.debug_level = atoi(argv[i]);
        } else {
            usage(argv[0], stderr);
            return 1;
        }
    }
    return claw_main(&opts);
}
