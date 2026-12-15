#ifndef CLAW_H
#define CLAW_H

struct claw_option {
    const char *config_path;
    const char *workspace;
    const char *session;
    int debug_level;
};

int claw_init(void **priv, void *opts);
void claw_run(void *handle);
void claw_exit(void *handle);
int claw_main(void *user_options);

#endif
