#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "channel/wechat.h"
#include "claw.h"
#include "config.h"
#include "utils/mongoose.h"
#include "utils/fs_util.h"

static volatile sig_atomic_t s_login_signo = 0;

static void login_signal_handler(int signo) {
    s_login_signo = signo;
}

static void print_usage(FILE *out, const char *prog, const struct claw_option *defaults) {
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
            defaults->debug_level);
}

static void usage(const char *prog, const struct claw_option *default_opts) {
    print_usage(stderr, prog, default_opts);
    exit(EXIT_FAILURE);
}

static void parse_args(int argc, char *argv[], struct claw_option *opts) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0) {
            print_usage(stdout, argv[0], opts);
            exit(EXIT_SUCCESS);
        } else if (strcmp(argv[i], "-c") == 0) {
            if (++i >= argc) usage(argv[0], opts);
            opts->config_path = argv[i];
        } else if (strcmp(argv[i], "-w") == 0) {
            if (++i >= argc) usage(argv[0], opts);
            opts->workspace = argv[i];
        } else if (strcmp(argv[i], "tui") == 0) {
            opts->tui_mode = 1;
        } else if (strcmp(argv[i], "wechat_login") == 0) {
            opts->wechat_login = 1;
        } else if (strcmp(argv[i], "-v") == 0) {
            if (++i >= argc) usage(argv[0], opts);
            char *endp = NULL;
            long lvl = strtol(argv[i], &endp, 10);
            if (!argv[i][0] || (endp && *endp != '\0') || lvl < 0 || lvl > 4) {
                usage(argv[0], opts);
            }
            /* Keep the public -v 0..4 mapping stable when adding gateway levels. */
            static const int levels[] = {MG_LL_NONE, MG_LL_ERROR, MG_LL_INFO, MG_LL_DEBUG, MG_LL_VERBOSE};
            opts->debug_level = levels[lvl];
        } else {
            usage(argv[0], opts);
        }
    }
}

static void claw_log_pfn(char ch, void *param) {
    (void)param;
    fputc((unsigned char)ch, stderr);
}

static int claw_wechat_login(const struct claw_option *opts) {
    const char *config_path = (opts && opts->config_path) ? opts->config_path : "./config.json";

    s_login_signo = 0;
    signal(SIGINT, login_signal_handler);
    signal(SIGTERM, login_signal_handler);

    struct claw_config cfg;
    config_defaults(&cfg);
    char err[512];
    if (config_load_file(&cfg, config_path, err, sizeof(err)) != 0) {
        fprintf(stderr, "iot-claw: error: %s\n", err);
        return -1;
    }
    if (strncmp(cfg.wechat.base_url, "http://", 7) != 0 &&
        strncmp(cfg.wechat.base_url, "https://", 8) != 0) {
        fprintf(stderr, "iot-claw: error: config 'wechat.base_url' must start with http:// or https://\n");
        return -1;
    }
    struct wechat_login_result res;
    if (wechat_qr_login(cfg.wechat.base_url, &s_login_signo, &res) != 0) {
        return -1;
    }
    int rc = config_save_wechat_credentials(config_path, res.token, res.base_url, res.account_id,
                                             err, sizeof(err));
    if (rc < 0) {
        fprintf(stderr, "iot-claw: warning: failed to save WeChat token to %s: %s\n",
                config_path, err);
        return -1;
    }
    if (rc == CONFIG_SYNC_PENDING && fs_sync_parent(config_path) != 0)
        fprintf(stderr, "iot-claw: warning: WeChat token saved, directory sync failed\n");
    printf("Saved wechat.token and wechat.base_url to %s (set wechat.enabled=true to enable)\n",
           config_path);
    fflush(stdout);
    return 0;
}

int main(int argc, char *argv[]) {
    struct claw_option opts = {
        .config_path = "./config.json",
        .workspace = NULL,
        .tui_mode = 0,
        .debug_level = MG_LL_ERROR,
    };

    mg_log_set_fn(claw_log_pfn, NULL);
    parse_args(argc, argv, &opts);
    mg_log_set(opts.debug_level);

    MG_INFO(("iot-claw version : v%s", "0.1.0"));
    if (opts.wechat_login) {
        return claw_wechat_login(&opts) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    claw_main(&opts);

    return 0;
}
