#ifndef CLAW_H
#define CLAW_H

struct claw_option {
    const char *config_path;
    const char *workspace;
    int tui_mode;
    int wechat_login;
    int debug_level;
};

int claw_main(const struct claw_option *opts);

#endif
