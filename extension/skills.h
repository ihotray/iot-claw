#ifndef CLAW_SKILLS_H
#define CLAW_SKILLS_H

#include <stddef.h>

struct skills;

struct skills *skills_load(const char *workspace);
int skills_can_update(const char *workspace, const char *id, const char *content);
void skills_destroy(struct skills *skills);
size_t skills_count(const struct skills *skills);
char *skills_format_list(const struct skills *skills);
const char *skills_body_status(const struct skills *skills, const char *id);
char *skills_build_prompt(const struct skills *skills);

#endif
