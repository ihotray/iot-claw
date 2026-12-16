#include "extension/memory.h"
#include "tests/test_util.h"
#include "utils/cJSON.h"
#include "utils/fs_util.h"

#include <sys/stat.h>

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

static void test_create_sanitize_append_reload(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct memory *m = memory_create(ws, "a:b/c", 10);
    TEST_ASSERT(m != NULL);
    TEST_ASSERT(memory_history_count(m) == 0);
    char path[700];
    snprintf(path, sizeof(path), "%s/sessions/a_b_c.jsonl", ws);
    struct stat st;
    TEST_ASSERT(stat(path, &st) == 0);

    cJSON *turn = make_pair("u1", "a1");
    TEST_ASSERT(memory_append_turn(m, turn) == 0);
    cJSON_Delete(turn);
    TEST_ASSERT(memory_history_count(m) == 2);
    TEST_ASSERT(file_lines(path) == 2);
    memory_destroy(m);

    m = memory_create(ws, "a:b/c", 10);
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

static void test_trim_by_complete_turns(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    char path[700];
    snprintf(path, sizeof(path), "%s/sessions/s.jsonl", ws);
    struct memory *m = memory_create(ws, "s", 4);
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
    struct memory *m = memory_create(ws, "s", 5);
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
    m = memory_create(ws, "small", 2);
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
    struct memory *m = memory_create(ws, "inc", 10);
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
    m = memory_create(ws, "ok", 10);
    TEST_ASSERT(m != NULL);
    TEST_ASSERT(memory_history_count(m) == 4);
    memory_destroy(m);

    /* Corrupt line skipped, valid lines loaded. */
    snprintf(path, sizeof(path), "%s/corrupt.jsonl", dir);
    test_write_file(path,
        "{\"role\":\"user\",\"content\":\"one\"}\n"
        "{broken json\n"
        "{\"role\":\"assistant\",\"content\":\"two\"}\n");
    m = memory_create(ws, "corrupt", 10);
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
    struct memory *m = memory_create(ws, "c", 10);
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

static void test_compaction_bounds_disk_growth(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    char path[700];
    snprintf(path, sizeof(path), "%s/sessions/s.jsonl", ws);
    struct memory *m = memory_create(ws, "s", 2);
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
    m = memory_create(ws, "s", 2);
    TEST_ASSERT(m != NULL);
    TEST_ASSERT(memory_history_count(m) == 2);
    memory_destroy(m);
    test_remove_tree(ws);
}

int main(void) {
    test_create_sanitize_append_reload();
    test_trim_by_complete_turns();
    test_tool_group_trim_preserves_turn();
    test_load_incomplete_group_and_corrupt_lines();
    test_clear_and_invalid_inputs();
    test_compaction_bounds_disk_growth();
    printf("test_memory: OK\n");
    return 0;
}
