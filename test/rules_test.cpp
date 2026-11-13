#include "../src/ConvictionSmartAI.cpp"
#include <string>
// Runs every tuning rule over the retail INI lines it targets and prints before/after for a sample.
int main(int argc, char** argv) {
    strcpy_s(g_dir, argv[1]);
    LoadConfig();
    g_log = stdout;
    const char* vdir = argv[2];
    int total = 0, changed = 0;
    for (const Target& t : kTargets) {
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s/%s", vdir, t.file);
        FILE* f = fopen(path, "rb");
        if (!f) { printf("missing %s\n", path); continue; }
        char line[4096], sec[256] = "";
        int shown = 0;
        while (fgets(line, sizeof(line), f)) {
            size_t n = strlen(line);
            while (n && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = 0;
            if (line[0] == '[' && n && line[n-1] == ']') { snprintf(sec, sizeof(sec), "%.*s", (int)n - 2, line + 1); continue; }
            if (_stricmp(sec, t.section)) continue;
            char* eq = strchr(line, '=');
            if (!eq || (size_t)(eq - line) != strlen(t.key) || strncmp(line, t.key, eq - line)) continue;
            char v[kValMax];
            strncpy_s(v, eq + 1, _TRUNCATE);
            std::string before = v;
            ++total;
            if (ApplyRule(t.rule, v, sizeof(v)) && before != v) {
                ++changed;
                bool show = (t.rule == R_Diversion) ? (strstr(v, "INTERRUPTED_RADIO") || strstr(v, "AI_HEAR_GUNFIRE,") || strstr(v, "HEAR_BODY_FALL") || strstr(v, "RT_Disruption")) : shown < 1;
                if (show && !strcmp(t.file, "npcconfig.ini") || (show && t.rule == R_Diversion) || (show && t.rule >= R_LKP)) {
                    printf("%s [%s] %s\n  - %s\n  + %s\n", t.file, t.section, t.key, before.c_str(), v);
                    ++shown;
                }
            } else if (t.rule == R_Diversion && strstr(v, "RT_Disruption") && shown < 1) {
                printf("unchanged disruption row: %s\n", v); ++shown;
            }
        }
        fclose(f);
    }
    printf("%d values, %d changed; diversion stats: rows %d range %d prop %d delay %d post %d overrides %d\n", total, changed,
           g_div.rows, g_div.range, g_div.prop, g_div.delay, g_div.post, g_div.overrides);
}
