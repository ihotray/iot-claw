#include "extension/memory.h"
#include "tests/test_util.h"
#include "utils/cJSON.h"
#include "utils/fs_util.h"

#include <sys/stat.h>
#include <signal.h>
#include <sys/resource.h>

static cJSON *make_msg(const char *role, const char *content) {
    cJSON *o = cJSON_CreateObject();
    TEST_ASSERT(o != NULL);
    cJSON_AddStringToObject(o, "role", role);
    cJSON_AddStringToObject(o, "content", content);
    return o;
}

static cJSON *make_tool_call_msg(void) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "role", "assistant");
    cJSON_AddNullToObject(o, "content");
    cJSON *calls = cJSON_AddArrayToObject(o, "tool_calls");
    cJSON *c1 = cJSON_CreateObject();
    cJSON_AddStringToObject(c1, "id", "c1");
    cJSON_AddStringToObject(c1, "type", "function");
    cJSON *f1 = cJSON_AddObjectToObject(c1, "function");
    cJSON_AddStringToObject(f1, "name", "shell");
    cJSON_AddStringToObject(f1, "arguments", "{}");
    cJSON_AddItemToArray(calls, c1);
    return o;
}

static cJSON *make_tool_result_msg(const char *id, const char *content) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "role", "tool");
    cJSON_AddStringToObject(o, "tool_call_id", id);
    cJSON_AddStringToObject(o, "content", content);
    return o;
}

static cJSON *make_pair(const char *u, const char *a) {
    cJSON *arr = cJSON_CreateArray();
    cJSON_AddItemToArray(arr, make_msg("user", u));
    cJSON_AddItemToArray(arr, make_msg("assistant", a));
    return arr;
}

static long file_lines(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    long lines = 0;
    int ch;
    while ((ch = fgetc(f)) != EOF) {
        if (ch == '\n') lines++;
    }
    fclose(f);
    return lines;
}

static struct memory *create_mem(const char *ws, const char *key, int max) {
    char dir[700];
    snprintf(dir, sizeof(dir), "%s/sessions", ws);
    return memory_create(dir, key, max);
}

static void test_create_sanitize_append_reload(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct memory *m = create_mem(ws, "a:b/c", 10);
    TEST_ASSERT(m != NULL);
    TEST_ASSERT(memory_history_count(m) == 0);
    char path[700];
    snprintf(path, sizeof(path), "%s/sessions/a%%3Ab%%2Fc.jsonl", ws);
    struct stat st;
    TEST_ASSERT(stat(path, &st) != 0);

    cJSON *turn = make_pair("u1", "a1");
    TEST_ASSERT(memory_append_turn(m, turn) == 0);
    cJSON_Delete(turn);
    TEST_ASSERT(stat(path, &st) == 0);
    TEST_ASSERT(memory_history_count(m) == 2);
    TEST_ASSERT(file_lines(path) == 2);
    memory_destroy(m);

    m = create_mem(ws, "a:b/c", 10);
    TEST_ASSERT(m != NULL);
    const cJSON *h = memory_history(m);
    TEST_ASSERT(cJSON_IsArray(h));
    TEST_ASSERT(memory_history_count(m) == 2);
    const cJSON *m0 = cJSON_GetArrayItem(h, 0);
    const cJSON *m1 = cJSON_GetArrayItem(h, 1);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(m0, "content")), "u1") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(m1, "content")), "a1") == 0);
    memory_destroy(m);
    test_remove_tree(ws);
}

static void test_peer_filenames_collision_free_and_bounded(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    const char *keys[] = {"mqtt_topic/A", "mqtt_topic:A", "mqtt_topic_A", "mqtt_topic%2FA"};
    const char *expected[] = {"mqtt_topic%2FA.jsonl", "mqtt_topic%3AA.jsonl",
                              "mqtt_topic_A.jsonl", "mqtt_topic%252FA.jsonl"};
    for (size_t i = 0; i < 4; i++) {
        struct memory *m = create_mem(ws, keys[i], 10);
        TEST_ASSERT(m != NULL);
        char marker[32];
        snprintf(marker, sizeof(marker), "marker-%zu", i);
        cJSON *turn = make_pair(marker, "resp");
        TEST_ASSERT(memory_append_turn(m, turn) == 0);
        cJSON_Delete(turn);
        memory_destroy(m);
        char path[700];
        snprintf(path, sizeof(path), "%s/sessions/%s", ws, expected[i]);
        struct stat st;
        TEST_ASSERT(stat(path, &st) == 0);
        TEST_ASSERT(file_lines(path) == 2);
    }
    for (size_t i = 0; i < 4; i++) {
        struct memory *m = create_mem(ws, keys[i], 10);
        TEST_ASSERT(m != NULL);
        TEST_ASSERT(memory_history_count(m) == 2);
        char marker[32];
        snprintf(marker, sizeof(marker), "marker-%zu", i);
        const cJSON *h = memory_history(m);
        TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 0), "content")),
                           marker) == 0);
        memory_destroy(m);
    }

    /* Long peer keys must stay within NAME_MAX and remain distinct. */
    char long_a[300], long_b[300];
    memset(long_a, 'a', sizeof(long_a));
    memset(long_b, 'a', sizeof(long_b));
    long_a[0] = 'k';
    long_b[0] = 'k';
    long_a[sizeof(long_a) - 1] = '\0';
    long_b[sizeof(long_b) - 1] = '\0';
    long_b[sizeof(long_b) - 2] = 'b';
    struct memory *ma = create_mem(ws, long_a, 10);
    struct memory *mb = create_mem(ws, long_b, 10);
    TEST_ASSERT(ma != NULL && mb != NULL);
    cJSON *ta = make_pair("only-a", "ra");
    cJSON *tb = make_pair("only-b", "rb");
    TEST_ASSERT(memory_append_turn(ma, ta) == 0);
    TEST_ASSERT(memory_append_turn(mb, tb) == 0);
    cJSON_Delete(ta);
    cJSON_Delete(tb);
    memory_destroy(ma);
    memory_destroy(mb);
    ma = create_mem(ws, long_a, 10);
    TEST_ASSERT(ma != NULL && memory_history_count(ma) == 2);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(memory_history(ma), 0), "content")),
                       "only-a") == 0);
    memory_destroy(ma);
    test_remove_tree(ws);
}

static void test_trim_by_complete_turns(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    char path[700];
    snprintf(path, sizeof(path), "%s/sessions/s.jsonl", ws);
    struct memory *m = create_mem(ws, "s", 4);
    TEST_ASSERT(m != NULL);

    cJSON *t1 = make_pair("u1", "a1");
    cJSON *t2 = make_pair("u2", "a2");
    cJSON *t3 = make_pair("u3", "a3");
    TEST_ASSERT(memory_append_turn(m, t1) == 0);
    TEST_ASSERT(memory_append_turn(m, t2) == 0);
    TEST_ASSERT(memory_append_turn(m, t3) == 0);
    cJSON_Delete(t1);
    cJSON_Delete(t2);
    cJSON_Delete(t3);

    TEST_ASSERT(memory_history_count(m) == 4);
    const cJSON *h = memory_history(m);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 0), "content")), "u2") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 1), "content")), "a2") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 2), "content")), "u3") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 3), "content")), "a3") == 0);
    TEST_ASSERT(file_lines(path) == 6);
    memory_destroy(m);
    test_remove_tree(ws);
}

static void test_tool_group_trim_preserves_turn(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct memory *m = create_mem(ws, "s", 5);
    TEST_ASSERT(m != NULL);

    cJSON *t1 = make_pair("old", "old-a");
    TEST_ASSERT(memory_append_turn(m, t1) == 0);
    cJSON_Delete(t1);

    cJSON *t2 = cJSON_CreateArray();
    cJSON_AddItemToArray(t2, make_msg("user", "q"));
    cJSON_AddItemToArray(t2, make_tool_call_msg());
    cJSON_AddItemToArray(t2, make_tool_result_msg("c1", "r1"));
    cJSON_AddItemToArray(t2, make_msg("assistant", "final"));
    TEST_ASSERT(memory_append_turn(m, t2) == 0);
    cJSON_Delete(t2);

    TEST_ASSERT(memory_history_count(m) == 4);
    const cJSON *h = memory_history(m);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 0), "role")), "user") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 0), "content")), "q") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 1), "role")), "assistant") == 0);
    TEST_ASSERT(cJSON_IsArray(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 1), "tool_calls")));
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 2), "role")), "tool") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 3), "content")), "final") == 0);
    memory_destroy(m);

    /* Newest single turn larger than max is kept whole. */
    m = create_mem(ws, "small", 2);
    TEST_ASSERT(m != NULL);
    cJSON *big = cJSON_CreateArray();
    cJSON_AddItemToArray(big, make_msg("user", "q2"));
    cJSON_AddItemToArray(big, make_tool_call_msg());
    cJSON_AddItemToArray(big, make_tool_result_msg("c1", "r1"));
    cJSON_AddItemToArray(big, make_msg("assistant", "final2"));
    TEST_ASSERT(memory_append_turn(m, big) == 0);
    cJSON_Delete(big);
    TEST_ASSERT(memory_history_count(m) == 4);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(memory_history(m), 0), "content")), "q2") == 0);
    memory_destroy(m);
    test_remove_tree(ws);
}

static void test_load_incomplete_group_and_corrupt_lines(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    char dir[600], path[700];
    snprintf(dir, sizeof(dir), "%s/sessions", ws);
    TEST_ASSERT(fs_mkdir_p(dir) == 0);
    snprintf(path, sizeof(path), "%s/inc.jsonl", dir);
    test_write_file(path,
        "{\"role\":\"user\",\"content\":\"hi\"}\n"
        "{\"role\":\"assistant\",\"content\":null,\"tool_calls\":["
        "{\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":\"shell\",\"arguments\":\"{}\"}},"
        "{\"id\":\"c2\",\"type\":\"function\",\"function\":{\"name\":\"shell\",\"arguments\":\"{}\"}}]}\n"
        "{\"role\":\"tool\",\"tool_call_id\":\"c1\",\"content\":\"r1\"}\n");
    struct memory *m = create_mem(ws, "inc", 10);
    TEST_ASSERT(m != NULL);
    TEST_ASSERT(memory_history_count(m) == 1);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(memory_history(m), 0), "content")), "hi") == 0);
    TEST_ASSERT(file_lines(path) == 3);
    memory_destroy(m);

    /* Complete tool group is retained. */
    snprintf(path, sizeof(path), "%s/ok.jsonl", dir);
    test_write_file(path,
        "{\"role\":\"user\",\"content\":\"hi\"}\n"
        "{\"role\":\"assistant\",\"content\":null,\"tool_calls\":["
        "{\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":\"shell\",\"arguments\":\"{}\"}}]}\n"
        "{\"role\":\"tool\",\"tool_call_id\":\"c1\",\"content\":\"r1\"}\n"
        "{\"role\":\"assistant\",\"content\":\"final\"}\n");
    m = create_mem(ws, "ok", 10);
    TEST_ASSERT(m != NULL);
    TEST_ASSERT(memory_history_count(m) == 4);
    memory_destroy(m);

    /* Corrupt line skipped, valid lines loaded. */
    snprintf(path, sizeof(path), "%s/corrupt.jsonl", dir);
    test_write_file(path,
        "{\"role\":\"user\",\"content\":\"one\"}\n"
        "{broken json\n"
        "{\"role\":\"assistant\",\"content\":\"two\"}\n");
    m = create_mem(ws, "corrupt", 10);
    TEST_ASSERT(m != NULL);
    TEST_ASSERT(memory_history_count(m) == 2);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(memory_history(m), 0), "content")), "one") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(memory_history(m), 1), "content")), "two") == 0);
    memory_destroy(m);
    test_remove_tree(ws);
}

static void test_clear_and_invalid_inputs(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    char path[700];
    snprintf(path, sizeof(path), "%s/sessions/c.jsonl", ws);
    struct memory *m = create_mem(ws, "c", 10);
    TEST_ASSERT(m != NULL);
    cJSON *turn = make_pair("u", "a");
    TEST_ASSERT(memory_append_turn(m, turn) == 0);
    cJSON_Delete(turn);
    TEST_ASSERT(file_lines(path) == 2);

    cJSON *bad_obj = cJSON_CreateObject();
    TEST_ASSERT(memory_append_turn(m, bad_obj) == -1);
    cJSON_Delete(bad_obj);
    TEST_ASSERT(memory_append_turn(m, NULL) == -1);
    cJSON *bad_arr = cJSON_CreateArray();
    cJSON *no_role = cJSON_CreateObject();
    cJSON_AddStringToObject(no_role, "content", "x");
    cJSON_AddItemToArray(bad_arr, no_role);
    TEST_ASSERT(memory_append_turn(m, bad_arr) == -1);
    cJSON_Delete(bad_arr);
    TEST_ASSERT(file_lines(path) == 2);
    TEST_ASSERT(memory_history_count(m) == 2);

    TEST_ASSERT(memory_clear(m) == 0);
    TEST_ASSERT(memory_history_count(m) == 0);
    struct stat st;
    TEST_ASSERT(stat(path, &st) == 0);
    TEST_ASSERT(st.st_size == 0);

    cJSON *after = make_pair("u2", "a2");
    TEST_ASSERT(memory_append_turn(m, after) == 0);
    cJSON_Delete(after);
    TEST_ASSERT(memory_history_count(m) == 2);
    TEST_ASSERT(file_lines(path) == 2);
    memory_destroy(m);
    test_remove_tree(ws);
}

static void test_load_normalizes_orphans(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    char dir[600], path[700];
    snprintf(dir, sizeof(dir), "%s/sessions", ws);
    TEST_ASSERT(fs_mkdir_p(dir) == 0);
    snprintf(path, sizeof(path), "%s/orphan.jsonl", dir);
    test_write_file(path,
        "{\"role\":\"assistant\",\"content\":\"leading\"}\n"
        "{\"role\":\"tool\",\"tool_call_id\":\"x\",\"content\":\"orphan\"}\n"
        "{\"role\":\"user\",\"content\":\"u1\"}\n"
        "{\"role\":\"assistant\",\"content\":null,\"tool_calls\":["
        "{\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":\"shell\",\"arguments\":\"{}\"}}]}\n"
        "{\"role\":\"tool\",\"tool_call_id\":\"bad\",\"content\":\"unmatched\"}\n"
        "{\"role\":\"user\",\"content\":\"u2\"}\n"
        "{\"role\":\"assistant\",\"content\":null,\"tool_calls\":["
        "{\"type\":\"function\",\"function\":{\"name\":\"shell\",\"arguments\":\"{}\"}}]}\n"
        "{\"role\":\"tool\",\"tool_call_id\":\"\",\"content\":\"orphan2\"}\n"
        "{\"role\":\"assistant\",\"content\":\"final\"}\n");
    struct memory *m = create_mem(ws, "orphan", 10);
    TEST_ASSERT(m != NULL);
    const cJSON *h = memory_history(m);
    TEST_ASSERT(memory_history_count(m) == 3);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 0), "role")), "user") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 0), "content")), "u1") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 1), "content")), "u2") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 2), "content")), "final") == 0);
    memory_destroy(m);
    test_remove_tree(ws);
}

static void test_large_messages_and_history_byte_budget(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct memory *m = create_mem(ws, "big", 10);
    TEST_ASSERT(m != NULL);

    size_t huge_len = 8UL * 1024UL * 1024UL + 16;
    char *huge = (char *)malloc(huge_len + 1);
    TEST_ASSERT(huge != NULL);
    memset(huge, 'a', huge_len);
    huge[huge_len] = '\0';
    cJSON *bad = cJSON_CreateArray();
    cJSON *bad_msg = cJSON_CreateObject();
    cJSON_AddStringToObject(bad_msg, "role", "user");
    cJSON_AddStringToObject(bad_msg, "content", huge);
    cJSON_AddItemToArray(bad, bad_msg);
    TEST_ASSERT(memory_append_turn(m, bad) == -1);
    cJSON_Delete(bad);
    TEST_ASSERT(memory_history_count(m) == 0);
    free(huge);

    size_t content_len = 4300UL * 1024UL;
    char *c1 = (char *)malloc(content_len + 1);
    char *c2 = (char *)malloc(content_len + 1);
    TEST_ASSERT(c1 != NULL && c2 != NULL);
    memset(c1, 'x', content_len);
    memset(c2, 'y', content_len);
    c1[content_len] = '\0';
    c2[content_len] = '\0';

    cJSON *t1 = cJSON_CreateArray();
    cJSON_AddItemToArray(t1, make_msg("user", "first"));
    cJSON_AddItemToArray(t1, make_msg("assistant", c1));
    TEST_ASSERT(memory_append_turn(m, t1) == 0);
    cJSON_Delete(t1);
    TEST_ASSERT(memory_history_count(m) == 2);

    cJSON *t2 = cJSON_CreateArray();
    cJSON_AddItemToArray(t2, make_msg("user", "second"));
    cJSON_AddItemToArray(t2, make_msg("assistant", c2));
    TEST_ASSERT(memory_append_turn(m, t2) == 0);
    cJSON_Delete(t2);
    TEST_ASSERT(memory_history_count(m) == 2);
    const cJSON *h = memory_history(m);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 0), "content")), "second") == 0);
    memory_destroy(m);

    /* Reload must preserve >4 MiB assistant line across tail-read boundary. */
    m = create_mem(ws, "big", 10);
    TEST_ASSERT(m != NULL);
    TEST_ASSERT(memory_history_count(m) == 2);
    h = memory_history(m);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 0), "content")), "second") == 0);
    TEST_ASSERT(strlen(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 1), "content"))) == content_len);
    free(c1);
    free(c2);
    memory_destroy(m);

    /* Truncated hashed filename (~<hash>) must not collide with an un-truncated key containing -<hash>. */
    char long_key[220];
    strcpy(long_key, "wechat_");
    memset(long_key + 7, 'a', 194);
    long_key[7 + 194] = '\0';

    char spoof_key[220];
    strcpy(spoof_key, "wechat_");
    memset(spoof_key + 7, 'a', 176);
    strcpy(spoof_key + 7 + 176, "-3ab2619ed2641894");

    struct memory *m_long = create_mem(ws, long_key, 10);
    struct memory *m_spoof = create_mem(ws, spoof_key, 10);
    TEST_ASSERT(m_long != NULL && m_spoof != NULL);
    cJSON *tl = make_pair("from-long", "reply-long");
    cJSON *ts = make_pair("from-spoof", "reply-spoof");
    TEST_ASSERT(memory_append_turn(m_long, tl) == 0);
    TEST_ASSERT(memory_append_turn(m_spoof, ts) == 0);
    cJSON_Delete(tl);
    cJSON_Delete(ts);
    memory_destroy(m_long);
    memory_destroy(m_spoof);

    m_long = create_mem(ws, long_key, 10);
    m_spoof = create_mem(ws, spoof_key, 10);
    TEST_ASSERT(memory_history_count(m_long) == 2);
    TEST_ASSERT(memory_history_count(m_spoof) == 2);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(memory_history(m_long), 0), "content")), "from-long") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(memory_history(m_spoof), 0), "content")), "from-spoof") == 0);
    memory_destroy(m_long);
    memory_destroy(m_spoof);
    test_remove_tree(ws);
}

static void test_compaction_bounds_disk_growth(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    char path[700];
    snprintf(path, sizeof(path), "%s/sessions/s.jsonl", ws);
    struct memory *m = create_mem(ws, "s", 2);
    TEST_ASSERT(m != NULL);
    for (int i = 0; i < 40; i++) {
        cJSON *turn = make_pair("u", "a");
        TEST_ASSERT(memory_append_turn(m, turn) == 0);
        cJSON_Delete(turn);
    }
    TEST_ASSERT(memory_history_count(m) == 2);
    long lines = file_lines(path);
    TEST_ASSERT(lines > 0 && lines < 40);
    memory_destroy(m);
    m = create_mem(ws, "s", 2);
    TEST_ASSERT(m != NULL);
    TEST_ASSERT(memory_history_count(m) == 2);
    memory_destroy(m);
    test_remove_tree(ws);
}

static void test_compaction_split_format_and_apply(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct memory *m = create_mem(ws, "compact", 8);
    TEST_ASSERT(m != NULL);
    int split = 0;
    for (int i = 1; i <= 3; i++) {
        char u[16], a[16];
        snprintf(u, sizeof(u), "u%d", i);
        snprintf(a, sizeof(a), "a%d", i);
        cJSON *turn = make_pair(u, a);
        TEST_ASSERT(memory_append_turn(m, turn) == 0);
        cJSON_Delete(turn);
        TEST_ASSERT(memory_compaction_split(m, 32768, &split) == 0);
    }
    /* 4th turn hits high watermark (8 messages). */
    cJSON *t4 = make_pair("u4", "a4");
    TEST_ASSERT(memory_append_turn(m, t4) == 0);
    cJSON_Delete(t4);
    TEST_ASSERT(memory_compaction_split(m, 32768, &split) == 1);
    TEST_ASSERT(split == 6);

    char *transcript = memory_format_prefix(m, split, 4096);
    TEST_ASSERT(transcript != NULL);
    TEST_ASSERT(strstr(transcript, "user: u1") != NULL);
    TEST_ASSERT(strstr(transcript, "assistant: a3") != NULL);
    TEST_ASSERT(strstr(transcript, "u4") == NULL);
    free(transcript);

    TEST_ASSERT(memory_apply_compaction(m, split, "Summary of turns 1-3", 8192) == 0);
    /* 2 summary messages + 2 kept messages (turn 4) = 4 messages (50% low watermark). */
    TEST_ASSERT(memory_history_count(m) == 4);
    TEST_ASSERT(memory_compaction_split(m, 32768, &split) == 0);
    memory_destroy(m);

    /* Reload from disk must preserve compacted summary + kept turn. */
    m = create_mem(ws, "compact", 8);
    TEST_ASSERT(m != NULL);
    TEST_ASSERT(memory_history_count(m) == 4);
    const cJSON *h = memory_history(m);
    const char *s0 = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(h, 0), "content"));
    const char *u4 = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(h, 2), "content"));
    TEST_ASSERT(s0 != NULL && strstr(s0, "Summary of turns 1-3") != NULL);
    TEST_ASSERT(u4 != NULL && strcmp(u4, "u4") == 0);

    /* UTF-8 truncation boundary & oversized summary cap check. */
    char big_utf8[40000];
    size_t pos = 0;
    while (pos + 3 < sizeof(big_utf8) - 1) {
        big_utf8[pos++] = (char)0xE4;
        big_utf8[pos++] = (char)0xB8;
        big_utf8[pos++] = (char)0xAD;
    }
    big_utf8[pos] = '\0';
    TEST_ASSERT(memory_apply_compaction(m, 4, big_utf8, 0) == 0);
    const cJSON *h2 = memory_history(m);
    const char *capped = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(h2, 0), "content"));
    TEST_ASSERT(capped != NULL);
    size_t clen = strlen(capped);
    TEST_ASSERT(clen <= 8 * 1024 + 64);
    /* Must end on a complete 3-byte UTF-8 character (0xAD). */
    TEST_ASSERT((unsigned char)capped[clen - 1] == 0xAD);
    /* Smaller dynamic cap (e.g. max_history_bytes/4 = 1024). */
    TEST_ASSERT(memory_apply_compaction(m, 2, big_utf8, 1024) == 0);
    const cJSON *h3 = memory_history(m);
    const char *capped_small = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(h3, 0), "content"));
    TEST_ASSERT(capped_small != NULL);
    size_t slen = strlen(capped_small);
    TEST_ASSERT(slen <= 1024 + 64);
    TEST_ASSERT((unsigned char)capped_small[slen - 1] == 0xAD);
    memory_destroy(m);

    /* Byte-size threshold triggers compaction even with few messages (2 turns < max_history_messages=40). */
    m = create_mem(ws, "compact-bytes", 40);
    TEST_ASSERT(m != NULL);
    char big[3000];
    memset(big, 'A', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    cJSON *b1 = make_pair("big-q1", big);
    TEST_ASSERT(memory_append_turn(m, b1) == 0);
    cJSON_Delete(b1);
    TEST_ASSERT(memory_compaction_split(m, 4096, &split) == 0); /* only 2 msgs, < 4 */
    cJSON *b2 = make_pair("big-q2", big);
    TEST_ASSERT(memory_append_turn(m, b2) == 0);
    cJSON_Delete(b2);
    TEST_ASSERT(memory_compaction_split(m, 4096, &split) == 1);
    TEST_ASSERT(split == 2);
    TEST_ASSERT(memory_apply_compaction(m, split, "Summary of big-q1", 1024) == 0);
    /* Now history is [summary_u, summary_a, big-q2, big]. Must NOT loop re-summarizing only the summary pair. */
    TEST_ASSERT(memory_compaction_split(m, 2048, &split) == 0);

    memory_destroy(m);
    test_remove_tree(ws);
}

static void test_fifo_session_rejected_without_blocking(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    char dir[700], path[800];
    snprintf(dir, sizeof(dir), "%s/sessions", ws);
    TEST_ASSERT(fs_mkdir_p(dir) == 0);
    snprintf(path, sizeof(path), "%s/fifo.jsonl", dir);
    TEST_ASSERT(mkfifo(path, 0644) == 0);
    struct memory *m = create_mem(ws, "fifo", 10);
    TEST_ASSERT(m == NULL);
    test_remove_tree(ws);
}

static void test_emergency_drop_persist_failure_rolls_back(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct memory *m = create_mem(ws, "edrop", 20);
    TEST_ASSERT(m != NULL);
    for (int i = 0; i < 4; i++) {
        char u[16];
        snprintf(u, sizeof(u), "u%d", i);
        cJSON *t = make_pair(u, "a");
        TEST_ASSERT(memory_append_turn(m, t) == 0);
        cJSON_Delete(t);
    }
    TEST_ASSERT(memory_history_count(m) == 8);
    char dir[700];
    snprintf(dir, sizeof(dir), "%s/sessions", ws);
    TEST_ASSERT(chmod(dir, 0555) == 0);
    int rc = memory_emergency_drop(m);
    TEST_ASSERT(chmod(dir, 0755) == 0);
    TEST_ASSERT(rc == 0);
    TEST_ASSERT(memory_history_count(m) == 8);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(
                           cJSON_GetArrayItem(memory_history(m), 0), "content")), "u0") == 0);
    /* Same in-memory history must allow a later retry that persists successfully. */
    TEST_ASSERT(memory_emergency_drop(m) == 1);
    TEST_ASSERT(memory_history_count(m) == 4);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(
                           cJSON_GetArrayItem(memory_history(m), 0), "content")), "u2") == 0);
    memory_destroy(m);
    m = create_mem(ws, "edrop", 20);
    TEST_ASSERT(m != NULL && memory_history_count(m) == 4);
    memory_destroy(m);
    test_remove_tree(ws);
}

static void test_compaction_persist_failure_rolls_back(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct memory *m = create_mem(ws, "compactfail", 6);
    TEST_ASSERT(m != NULL);
    for (int i = 0; i < 3; i++) {
        cJSON *t = make_pair("question", "answer");
        TEST_ASSERT(memory_append_turn(m, t) == 0);
        cJSON_Delete(t);
    }
    int split = 0;
    TEST_ASSERT(memory_compaction_split(m, 0, &split) == 1);
    TEST_ASSERT(split == 4);
    char dir[700];
    snprintf(dir, sizeof(dir), "%s/sessions", ws);
    TEST_ASSERT(chmod(dir, 0555) == 0);
    int rc = memory_apply_compaction(m, split, "Summary", 1024);
    TEST_ASSERT(chmod(dir, 0755) == 0);
    TEST_ASSERT(rc == -1);
    TEST_ASSERT(memory_history_count(m) == 6);
    const cJSON *h = memory_history(m);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(h, 0), "content")),
                       "question") == 0);
    memory_destroy(m);
    m = create_mem(ws, "compactfail", 6);
    TEST_ASSERT(m != NULL && memory_history_count(m) == 6);
    memory_destroy(m);
    test_remove_tree(ws);
}

static void test_short_write_preserves_next_turn(void) {
    char ws[512], path[640];
    test_make_tmpdir(ws, sizeof(ws));
    snprintf(path, sizeof(path), "%s/short.jsonl", ws);
    struct memory *mem = memory_create(ws, "short", 20);
    cJSON *turn = make_pair("user", "answer");
    struct rlimit old, limit;
    TEST_ASSERT(mem && getrlimit(RLIMIT_FSIZE, &old) == 0);
    limit = old;
    limit.rlim_cur = 12;
    void (*handler)(int) = signal(SIGXFSZ, SIG_IGN);
    TEST_ASSERT(setrlimit(RLIMIT_FSIZE, &limit) == 0);
    int rc = memory_append_turn(mem, turn);
    TEST_ASSERT(setrlimit(RLIMIT_FSIZE, &old) == 0);
    signal(SIGXFSZ, handler);
    struct stat st;
    TEST_ASSERT(rc != 0 && stat(path, &st) == 0 && st.st_size == 0);
    TEST_ASSERT(memory_history_count(mem) == 0);
    test_write_file(path, "{\"role\":\"use");
    TEST_ASSERT(memory_append_turn(mem, turn) == 0);
    memory_destroy(mem);
    mem = memory_create(ws, "short", 20);
    TEST_ASSERT(mem && memory_history_count(mem) == 2);
    memory_destroy(mem);
    cJSON_Delete(turn);
    test_remove_tree(ws);
}

static void test_compact_preserves_mode_and_ignores_tmp_symlink(void) {
    char ws[512], path[640], tmplink[660], victim[640];
    test_make_tmpdir(ws, sizeof(ws));
    snprintf(path, sizeof(path), "%s/sessions/sec.jsonl", ws);
    snprintf(tmplink, sizeof(tmplink), "%s.tmp", path);
    snprintf(victim, sizeof(victim), "%s/victim.txt", ws);
    test_write_file(victim, "KEEP_ME");

    struct memory *m = create_mem(ws, "sec", 4);
    TEST_ASSERT(m != NULL);
    cJSON *t1 = make_pair("q1", "a1");
    cJSON *t2 = make_pair("q2", "a2");
    TEST_ASSERT(memory_append_turn(m, t1) == 0);
    TEST_ASSERT(memory_append_turn(m, t2) == 0);
    cJSON_Delete(t1);
    cJSON_Delete(t2);

    TEST_ASSERT(symlink(victim, tmplink) == 0);
    TEST_ASSERT(memory_apply_compaction(m, 2, "sum", 1024) == 0);
    struct stat st;
    TEST_ASSERT(lstat(path, &st) == 0 && S_ISREG(st.st_mode));
    TEST_ASSERT((st.st_mode & 0777) == 0600);
    FILE *vf = fopen(victim, "rb");
    char vbuf[32] = {0};
    TEST_ASSERT(vf != NULL && fread(vbuf, 1, sizeof(vbuf) - 1, vf) == 7);
    fclose(vf);
    TEST_ASSERT(strcmp(vbuf, "KEEP_ME") == 0);

    /* memory_clear must reject symlinks rather than truncating their target. */
    TEST_ASSERT(unlink(path) == 0);
    TEST_ASSERT(symlink(victim, path) == 0);
    TEST_ASSERT(memory_clear(m) != 0);
    vf = fopen(victim, "rb");
    memset(vbuf, 0, sizeof(vbuf));
    TEST_ASSERT(vf != NULL && fread(vbuf, 1, sizeof(vbuf) - 1, vf) == 7);
    fclose(vf);
    TEST_ASSERT(strcmp(vbuf, "KEEP_ME") == 0);

    memory_destroy(m);
    test_remove_tree(ws);
}

int main(void) {
    test_short_write_preserves_next_turn();
    test_compact_preserves_mode_and_ignores_tmp_symlink();
    test_create_sanitize_append_reload();
    test_peer_filenames_collision_free_and_bounded();
    test_trim_by_complete_turns();
    test_tool_group_trim_preserves_turn();
    test_load_incomplete_group_and_corrupt_lines();
    test_load_normalizes_orphans();
    test_clear_and_invalid_inputs();
    test_large_messages_and_history_byte_budget();
    test_compaction_bounds_disk_growth();
    test_compaction_split_format_and_apply();
    test_fifo_session_rejected_without_blocking();
    test_emergency_drop_persist_failure_rolls_back();
    test_compaction_persist_failure_rolls_back();
    printf("test_memory: OK\n");
    return 0;
}
