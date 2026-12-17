#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "claw.h"
#include "utils/mongoose.h"

static void print_usage(FILE *out, const char *prog, const struct claw_option *defaults,
                        int default_debug_level) {
    fprintf(out,
            "iot-claw - lightweight IoT assistant\n"
            "Usage: %s [OPTIONS] [tui | wechat_login]\n"
            "  -c PATH        - config file, default: '%s'\n"
            "  -w DIR         - workspace directory, default: './workspace' or config value\n"
            "  tui            - interactive TUI mode only (default: daemon mode)\n"
            "  wechat_login   - interactive WeChat iLink QR login and save token to config\n"
            "  -v LEVEL       - debug level, 0..4, default: %d\n"
            "  -h             - show this help\n",
            prog, defaults->config_path ? defaults->config_path : "./config.json",
            default_debug_level);
}

static void usage(const char *prog, const struct claw_option *default_opts, int default_debug_level) {
    print_usage(stderr, prog, default_opts, default_debug_level);
    exit(EXIT_FAILURE);
}

static void parse_args(int argc, char *argv[], struct claw_option *opts, int *debug_level) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0) {
            print_usage(stdout, argv[0], opts, *debug_level);
            exit(EXIT_SUCCESS);
        } else if (strcmp(argv[i], "-c") == 0) {
            if (++i >= argc) usage(argv[0], opts, *debug_level);
            opts->config_path = argv[i];
        } else if (strcmp(argv[i], "-w") == 0) {
            if (++i >= argc) usage(argv[0], opts, *debug_level);
            opts->workspace = argv[i];
        } else if (strcmp(argv[i], "tui") == 0) {
            opts->tui_mode = 1;
        } else if (strcmp(argv[i], "wechat_login") == 0) {
            opts->wechat_login = 1;
        } else if (strcmp(argv[i], "-v") == 0) {
            if (++i >= argc) usage(argv[0], opts, *debug_level);
            char *endp = NULL;
            long lvl = strtol(argv[i], &endp, 10);
            if (!argv[i][0] || (endp && *endp != '\0') || lvl < 0 || lvl > 4) {
                usage(argv[0], opts, *debug_level);
            }
            *debug_level = (int)lvl;
        } else {
            usage(argv[0], opts, *debug_level);
        }
    }
}

static void claw_log_pfn(char ch, void *param) {
    (void)param;
    fputc((unsigned char)ch, stderr);
}

int main(int argc, char *argv[]) {
    struct claw_option opts = {
        .config_path = "./config.json",
        .workspace = NULL,
        .tui_mode = 0,
    };
    int debug_level = MG_LL_ERROR;

    parse_args(argc, argv, &opts, &debug_level);
    mg_log_set_fn(claw_log_pfn, NULL);
    mg_log_set(debug_level);

    MG_INFO(("iot-claw version : v%s", "0.1.0"));
    claw_main(&opts);

    return 0;
}
