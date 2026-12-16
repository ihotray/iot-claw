#include "extension/skills.h"
#include "tests/test_util.h"
#include "utils/fs_util.h"

static void write_skill(const char *ws, const char *dir_name, const char *content) {
    char dir[700], path[800];
    snprintf(dir, sizeof(dir), "%s/skills/%s", ws, dir_name);
    TEST_ASSERT(fs_mkdir_p(dir) == 0);
    snprintf(path, sizeof(path), "%s/SKILL.md", dir);
    test_write_file(path, content);
}

static void test_frontmatter_parse(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    write_skill(ws, "weather",
        "---\n"
        "name: weather\n"
        "description: \"Get current weather\"\n"
        "homepage: https://example.com\n"
        "---\n"
        "\n# Weather\n\nUse wttr.in.\n");

    struct skills *sk = skills_load(ws);
    TEST_ASSERT(sk != NULL);
    TEST_ASSERT(skills_count(sk) == 1);
    char *prompt = skills_build_prompt(sk);
    TEST_ASSERT(prompt != NULL);
    TEST_ASSERT(strstr(prompt, "weather") != NULL);
    TEST_ASSERT(strstr(prompt, "Get current weather") != NULL);
    TEST_ASSERT(strstr(prompt, "Use wttr.in.") != NULL);
    TEST_ASSERT(strstr(prompt, "name: weather") == NULL);
    TEST_ASSERT(strstr(prompt, "homepage:") == NULL);
    free(prompt);
    skills_destroy(sk);
    test_remove_tree(ws);
}

static void test_no_frontmatter_fallback_and_sorting(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    write_skill(ws, "zebra",
        "---\nname: zebra\ndescription: Last skill\n---\nZ body\n");
    write_skill(ws, "alpha",
        "---\nname: alpha\ndescription: First skill\n---\nAlpha body\n");
    write_skill(ws, "demo", "# Demo\n\nFirst paragraph here.\n\nSecond paragraph\n");

    struct skills *sk = skills_load(ws);
    TEST_ASSERT(sk != NULL);
    TEST_ASSERT(skills_count(sk) == 3);
    char *prompt = skills_build_prompt(sk);
    TEST_ASSERT(prompt != NULL);
    TEST_ASSERT(strstr(prompt, "demo") != NULL);
    TEST_ASSERT(strstr(prompt, "- demo: First paragraph here.\n") != NULL);
    const char *pa = strstr(prompt, "### Skill: alpha");
    const char *pd = strstr(prompt, "### Skill: demo");
    const char *pz = strstr(prompt, "### Skill: zebra");
    TEST_ASSERT(pa != NULL && pd != NULL && pz != NULL);
    TEST_ASSERT(pa < pd && pd < pz);
    free(prompt);
    skills_destroy(sk);
    test_remove_tree(ws);
}

static void test_empty_and_truncation(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct skills *sk = skills_load(ws);
    TEST_ASSERT(sk != NULL);
    TEST_ASSERT(skills_count(sk) == 0);
    char *prompt = skills_build_prompt(sk);
    TEST_ASSERT(prompt != NULL);
    TEST_ASSERT(strcmp(prompt, "") == 0);
    free(prompt);
    skills_destroy(sk);

    char big[21000];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    char content[22000];
    snprintf(content, sizeof(content),
        "---\nname: huge\ndescription: Big skill\n---\n%s\n", big);
    write_skill(ws, "huge", content);

    sk = skills_load(ws);
    TEST_ASSERT(sk != NULL);
    prompt = skills_build_prompt(sk);
    TEST_ASSERT(prompt != NULL);
    TEST_ASSERT(strlen(prompt) <= 16384);
    TEST_ASSERT(strstr(prompt, "[skills truncated]") != NULL);
    free(prompt);
    skills_destroy(sk);
    test_remove_tree(ws);
}

static void test_list_text(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct skills *sk = skills_load(ws);
    TEST_ASSERT(sk != NULL);
    char *text = skills_format_list(sk);
    TEST_ASSERT(text != NULL);
    TEST_ASSERT(strcmp(text, "Skills (0): none") == 0);
    free(text);
    skills_destroy(sk);

    write_skill(ws, "zebra", "---\nname: zebra\ndescription: Last skill\n---\nBody\n");
    write_skill(ws, "alpha", "---\nname: alpha\ndescription: First skill\n---\nBody\n");
    sk = skills_load(ws);
    TEST_ASSERT(sk != NULL);
    text = skills_format_list(sk);
    TEST_ASSERT(text != NULL);
    TEST_ASSERT(strstr(text, "Skills (2):\n") != NULL);
    TEST_ASSERT(strstr(text, "- alpha: First skill") != NULL);
    TEST_ASSERT(strstr(text, "- zebra: Last skill") != NULL);
    TEST_ASSERT(strstr(text, "- alpha: First skill") < strstr(text, "- zebra: Last skill"));
    free(text);
    skills_destroy(sk);
    test_remove_tree(ws);
}

static void test_repo_weather_skill(void) {
    FILE *f = fopen("workspace/skills/weather/SKILL.md", "rb");
    TEST_ASSERT(f != NULL);
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    TEST_ASSERT(len > 0);
    rewind(f);
    char *buf = (char *)malloc((size_t)len + 1);
    TEST_ASSERT(buf != NULL);
    TEST_ASSERT(fread(buf, 1, (size_t)len, f) == (size_t)len);
    buf[len] = '\0';
    fclose(f);
    TEST_ASSERT(strstr(buf, "name: weather") != NULL);
    TEST_ASSERT(strstr(buf, "wttr.in") != NULL);
    TEST_ASSERT(strstr(buf, "open-meteo") != NULL);
    TEST_ASSERT(strstr(buf, "shell") != NULL);
    free(buf);
}

int main(void) {
    test_frontmatter_parse();
    test_no_frontmatter_fallback_and_sorting();
    test_empty_and_truncation();
    test_list_text();
    test_repo_weather_skill();
    printf("test_skills: OK\n");
    return 0;
}
