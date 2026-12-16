#ifndef CLAW_SECRET_H
#define CLAW_SECRET_H

#include <stddef.h>

#include "config.h"

int secret_resolve_all(struct claw_config *cfg, char *err, size_t errlen);
void secret_scrub_env(const struct claw_config *cfg);
char *secret_redact_dup(const char *secret, const char *input);

#endif
