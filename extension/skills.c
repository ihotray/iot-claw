#include "extension/skills.h"

#include <ctype.h>
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SKILLS_PROMPT_MAX 16384
#define SKILLS_MAX_FILE_BYTES (256L * 1024L)
#define SKILLS_TRUNC_MARKER "\n[skills truncated]\n"

struct skill {
    char *name;
    char *description;
    char *body;
};

struct skills {
    struct skill *items;
    size_t count;
};

struct strbuf {
    char *data;
    size_t len;
    size_t cap;
};

static void sb_free(struct strbuf *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = sb->cap = 0;
}

static int sb_reserve(struct strbuf *sb, size_t extra) {
    if (sb->len + extra + 1 <= sb->cap) return 0;
    size_t newcap = sb->cap ? sb->cap * 2 : 256;
    while (newcap < sb->len + extra + 1) newcap *= 2;
    char *n = (char *)realloc(sb->data, newcap);
    if (!n) return -1;
    sb->data = n;
    sb->cap = newcap;
    return 0;
}

static int sb_append(struct strbuf *sb, const char *text) {
    size_t n = strlen(text);
    if (sb_reserve(sb, n) != 0) return -1;
    memcpy(sb->data + sb->len, text, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
    return 0;
}

static int sb_appendf(struct strbuf *sb, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        va_end(ap2);
        return -1;
    }
    if (sb_reserve(sb, (size_t)need) != 0) {
        va_end(ap2);
        return -1;
    }
    vsnprintf(sb->data + sb->len, (size_t)need + 1, fmt, ap2);
    va_end(ap2);
    sb->len += (size_t)need;
    return 0;
}

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long size = ftell(f);
    if (size < 0 || size > SKILLS_MAX_FILE_BYTES) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    char *buf = (char *)malloc((size_t)size + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)size, f);
    fclose(f);
    if (n != (size_t)size) {
        free(buf);
        return NULL;
    }
    buf[n] = '\0';
    return buf;
}

static char *trim_dup(const char *s, size_t len) {
    while (len > 0 && isspace((unsigned char)*s)) {
        s++;
        len--;
    }
    while (len > 0 && isspace((unsigned char)s[len - 1])) len--;
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') || (s[0] == '\'' && s[len - 1] == '\''))) {
        s++;
        len -= 2;
    }
    char *out = (char *)malloc(len + 1);
    if (!out) return NULL;
    memcpy(out, s, len);
    out[len] = '\0';
    return out;
}

static char *extract_description(const char *text) {
    struct strbuf sb = {0};
    const char *p = text;
    int started = 0;
    while (*p) {
        const char *end = strchr(p, '\n');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
        size_t first = 0;
        while (first < len && (p[first] == ' ' || p[first] == '\t')) first++;
        int heading = (first < len && p[first] == '#');
        if (len == 0) {
            if (started) break;
        } else if (!started) {
            if (!heading) {
                if (sb_append(&sb, "") != 0) return NULL;
                char *piece = trim_dup(p, len);
                if (!piece) {
                    sb_free(&sb);
                    return NULL;
                }
                if (sb_append(&sb, piece) != 0) {
                    free(piece);
                    sb_free(&sb);
                    return NULL;
                }
                free(piece);
                started = 1;
            }
        } else {
            if (heading) break;
            char *piece = trim_dup(p, len);
            if (!piece) {
                sb_free(&sb);
                return NULL;
            }
            if (sb_append(&sb, " ") != 0 || sb_append(&sb, piece) != 0) {
                free(piece);
                sb_free(&sb);
                return NULL;
            }
            free(piece);
        }
        if (!end) break;
        p = end + 1;
    }
    if (!sb.data) return strdup("");
    return sb.data;
}

static void parse_frontmatter(const char *content, const char *dir_name,
                              char **out_name, char **out_desc, char **out_body) {
    *out_name = NULL;
    *out_desc = NULL;
    *out_body = NULL;

    const char *body = content;
    const char *fm = NULL;
    const char *fm_end = NULL;
    if (strncmp(content, "---\n", 4) == 0 || strncmp(content, "---\r\n", 5) == 0) {
        const char *p = strchr(content, '\n');
        if (p) p++;
        fm = p;
        while (p && *p) {
            const char *line_end = strchr(p, '\n');
            size_t len = line_end ? (size_t)(line_end - p) : strlen(p);
            while (len > 0 && p[len - 1] == '\r') len--;
            if (len == 3 && strncmp(p, "---", 3) == 0) {
                fm_end = p;
                body = line_end ? line_end + 1 : p + strlen(p);
                break;
            }
            if (!line_end) break;
            p = line_end + 1;
        }
        if (!fm_end) {
            fm = NULL;
            body = content;
        }
    }

    if (fm && fm_end) {
        const char *p = fm;
        while (p < fm_end) {
            const char *line_end = strchr(p, '\n');
            if (!line_end || line_end > fm_end) line_end = fm_end;
            size_t len = (size_t)(line_end - p);
            while (len > 0 && p[len - 1] == '\r') len--;
            const char *colon = memchr(p, ':', len);
            if (colon) {
                size_t klen = (size_t)(colon - p);
                const char *key = p;
                while (klen > 0 && isspace((unsigned char)*key)) {
                    key++;
                    klen--;
                }
                while (klen > 0 && isspace((unsigned char)key[klen - 1])) klen--;
                const char *val = colon + 1;
                size_t vlen = len - (size_t)(val - p);
                char *parsed = trim_dup(val, vlen);
                if (parsed) {
                    if (klen == 4 && strncmp(key, "name", 4) == 0) {
                        free(*out_name);
                        *out_name = parsed;
                    } else if (klen == 11 && strncmp(key, "description", 11) == 0) {
                        free(*out_desc);
                        *out_desc = parsed;
                    } else {
                        free(parsed);
                    }
                }
            }
            p = line_end + (line_end < fm_end ? 1 : 0);
        }
    }

    if (!*out_name || !(*out_name)[0]) {
        free(*out_name);
        *out_name = strdup(dir_name);
    }
    if (!*out_desc || !(*out_desc)[0]) {
        free(*out_desc);
        *out_desc = extract_description(body);
    }
    while (*body == '\n' || *body == '\r') body++;
    *out_body = strdup(body);
}

static int cmp_skill(const void *a, const void *b) {
    const struct skill *sa = (const struct skill *)a;
    const struct skill *sb = (const struct skill *)b;
    return strcmp(sa->name, sb->name);
}

struct skills *skills_load(const char *workspace) {
    struct skills *sk = (struct skills *)calloc(1, sizeof(*sk));
    if (!sk) return NULL;
    if (!workspace || !workspace[0]) return sk;

    char dirpath[1300];
    snprintf(dirpath, sizeof(dirpath), "%s/skills", workspace);
    DIR *dir = opendir(dirpath);
    if (!dir) return sk;

    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char path[1800];
        snprintf(path, sizeof(path), "%s/%s/SKILL.md", dirpath, de->d_name);
        char *content = read_file(path);
        if (!content) continue;

        struct skill item = {0};
        parse_frontmatter(content, de->d_name, &item.name, &item.description, &item.body);
        free(content);
        if (!item.name || !item.name[0] || !item.description || !item.body) {
            free(item.name);
            free(item.description);
            free(item.body);
            continue;
        }
        struct skill *grown = (struct skill *)realloc(sk->items, (sk->count + 1) * sizeof(*sk->items));
        if (!grown) {
            free(item.name);
            free(item.description);
            free(item.body);
            break;
        }
        sk->items = grown;
        sk->items[sk->count++] = item;
    }
    closedir(dir);
    if (sk->count > 1) qsort(sk->items, sk->count, sizeof(*sk->items), cmp_skill);
    return sk;
}

void skills_destroy(struct skills *skills) {
    if (!skills) return;
    for (size_t i = 0; i < skills->count; i++) {
        free(skills->items[i].name);
        free(skills->items[i].description);
        free(skills->items[i].body);
    }
    free(skills->items);
    free(skills);
}

size_t skills_count(const struct skills *skills) {
    return skills ? skills->count : 0;
}

char *skills_format_list(const struct skills *skills) {
    struct strbuf sb = {0};
    size_t count = skills ? skills->count : 0;
    if (sb_appendf(&sb, "Skills (%zu):", count) != 0) {
        sb_free(&sb);
        return NULL;
    }
    if (count == 0) {
        if (sb_append(&sb, " none") != 0) {
            sb_free(&sb);
            return NULL;
        }
        return sb.data;
    }
    for (size_t i = 0; i < count; i++) {
        if (sb_appendf(&sb, "\n- %s: %s", skills->items[i].name, skills->items[i].description) != 0) {
            sb_free(&sb);
            return NULL;
        }
    }
    return sb.data;
}

char *skills_build_prompt(const struct skills *skills) {
    if (!skills || skills->count == 0) return strdup("");
    struct strbuf sb = {0};
    if (sb_append(&sb, "## Available skills\n\n") != 0) return NULL;
    for (size_t i = 0; i < skills->count; i++) {
        if (sb_appendf(&sb, "- %s: %s\n", skills->items[i].name, skills->items[i].description) != 0) {
            sb_free(&sb);
            return NULL;
        }
    }
    for (size_t i = 0; i < skills->count; i++) {
        if (sb_appendf(&sb, "\n### Skill: %s\n\n%s\n", skills->items[i].name, skills->items[i].body) != 0) {
            sb_free(&sb);
            return NULL;
        }
    }

    if (sb.len > SKILLS_PROMPT_MAX) {
        size_t marker_len = strlen(SKILLS_TRUNC_MARKER);
        size_t keep = SKILLS_PROMPT_MAX - marker_len;
        if (keep > 0 && (((unsigned char)sb.data[keep]) & 0xC0) == 0x80) {
            while (keep > 0 && (((unsigned char)sb.data[keep - 1]) & 0xC0) == 0x80) keep--;
            if (keep > 0) keep--;
        }
        char *out = (char *)malloc(keep + marker_len + 1);
        if (!out) {
            sb_free(&sb);
            return NULL;
        }
        memcpy(out, sb.data, keep);
        memcpy(out + keep, SKILLS_TRUNC_MARKER, marker_len);
        out[keep + marker_len] = '\0';
        sb_free(&sb);
        return out;
    }
    char *out = sb.data ? sb.data : strdup("");
    return out;
}
