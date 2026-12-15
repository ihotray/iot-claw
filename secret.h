#ifndef CLAW_SECRET_H
#define CLAW_SECRET_H

#include <stddef.h>

#include "config.h"

int secret_resolve_api_key(struct claw_config *cfg, char *err, size_t errlen);
char *secret_redact_dup(const char *secret, const char *input);

#endif
