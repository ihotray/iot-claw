#ifndef CLAW_H
#define CLAW_H

struct claw_option {
    const char *config_path;
    const char *workspace;
    const char *session;
    int debug_level;
};

int claw_main(struct claw_option *opts);

#endif
