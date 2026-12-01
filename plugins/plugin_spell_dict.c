#include "a2_plugin_api.h"
#include "a2_tmp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <curl/curl.h>
#include <jansson.h>
#include <sys/stat.h>
#include <ctype.h>
#include <unistd.h>
#include <stdint.h>

#if __has_include(<hunspell/hunspell.h>)
#include <hunspell/hunspell.h>
#else
#include <hunspell.h>
#endif

static const A2PluginAPI *g_api = NULL;
static Hunhandle *g_hunspell_handle = NULL;
static char g_current_spell_lang[32] = "";
static pthread_t g_dictionary_thread;
static bool g_dictionary_thread_active = false;
static bool g_dictionary_thread_finished = true;
static pthread_mutex_t g_dictionary_result_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool g_dictionary_result_ready = false;
static char g_dictionary_result_path[512];
static char g_dictionary_result_word[128];

static void wait_for_dictionary_thread(void) {
    if (g_dictionary_thread_active) {
        pthread_join(g_dictionary_thread, NULL);
        g_dictionary_thread_active = false;
    }
}

static void mark_dictionary_thread_finished(void) {
    pthread_mutex_lock(&g_dictionary_result_mutex);
    g_dictionary_thread_finished = true;
    pthread_mutex_unlock(&g_dictionary_result_mutex);
}

static void strip_html_tags(char *str) {
    char *src = str;
    char *dst = str;
    int in_tag = 0;
    while (*src) {
        if (*src == '<') in_tag = 1;
        else if (*src == '>') in_tag = 0;
        else if (!in_tag) *dst++ = *src;
        src++;
    }
    *dst = '\0';
}

typedef struct {
    char *memory;
    size_t size;
} MemoryStruct;

static size_t WriteMemoryCallback(void *contents, size_t size, size_t nmemb, void *userp) {
    if (size != 0 && nmemb > SIZE_MAX / size) return 0;
    size_t realsize = size * nmemb;
    MemoryStruct *mem = (MemoryStruct *)userp;
    if (mem->size == SIZE_MAX || realsize > SIZE_MAX - mem->size - 1 ||
        realsize > 4 * 1024 * 1024 - mem->size) return 0;

    char *ptr = realloc(mem->memory, mem->size + realsize + 1);
    if (!ptr) return 0;

    mem->memory = ptr;
    memcpy(&(mem->memory[mem->size]), contents, realsize);
    mem->size += realsize;
    mem->memory[mem->size] = 0;

    return realsize;
}

typedef struct {
    char word[128];
} DictFetchData;

static void show_pending_dictionary_result(EditorState *state) {
    char result_path[sizeof(g_dictionary_result_path)];
    char word[sizeof(g_dictionary_result_word)];

    pthread_mutex_lock(&g_dictionary_result_mutex);
    if (!g_dictionary_result_ready) {
        pthread_mutex_unlock(&g_dictionary_result_mutex);
        return;
    }
    snprintf(result_path, sizeof(result_path), "%s", g_dictionary_result_path);
    snprintf(word, sizeof(word), "%s", g_dictionary_result_word);
    g_dictionary_result_ready = false;
    g_dictionary_result_path[0] = '\0';
    pthread_mutex_unlock(&g_dictionary_result_mutex);

    g_api->create_new_window(result_path);
    g_api->set_status_msg(state, "Wiktionary: Definition opened for '%s'", word);
}

static void on_editor_idle(EditorState *state, void *event_data) {
    (void)event_data;
    pthread_mutex_lock(&g_dictionary_result_mutex);
    bool finished = g_dictionary_thread_finished;
    pthread_mutex_unlock(&g_dictionary_result_mutex);
    if (g_dictionary_thread_active && finished) {
        wait_for_dictionary_thread();
    }
    show_pending_dictionary_result(state);
}

static void *dictionary_fetch_thread(void *arg) {
    DictFetchData *data = (DictFetchData *)arg;
    
    char cache_dir[512];
    const char *home = getenv("HOME");
    int cache_dir_len = snprintf(cache_dir, sizeof(cache_dir), "%s/.a2/dict_cache",
                                 home ? home : ".");
    if (cache_dir_len < 0 || (size_t)cache_dir_len >= sizeof(cache_dir)) {
        free(data);
        mark_dictionary_thread_finished();
        return NULL;
    }
    mkdir(cache_dir, 0755);

    char cache_path[1024];
    int cache_prefix_len = snprintf(cache_path, sizeof(cache_path), "%s/en_", cache_dir);
    size_t word_len = strlen(data->word);
    if (cache_prefix_len < 0 || (size_t)cache_prefix_len >= sizeof(cache_path) ||
        word_len > (sizeof(cache_path) - (size_t)cache_prefix_len - sizeof(".json")) / 2) {
        free(data);
        mark_dictionary_thread_finished();
        return NULL;
    }
    static const char hex[] = "0123456789abcdef";
    size_t offset = (size_t)cache_prefix_len;
    for (size_t i = 0; i < word_len; i++) {
        unsigned char byte = (unsigned char)data->word[i];
        cache_path[offset++] = hex[byte >> 4];
        cache_path[offset++] = hex[byte & 0x0f];
    }
    memcpy(cache_path + offset, ".json", sizeof(".json"));

    FILE *f = fopen(cache_path, "r");
    char *json_text = NULL;

    if (f) {
        if (fseek(f, 0, SEEK_END) == 0) {
            long fsize = ftell(f);
            if (fsize >= 0 && fsize <= 4 * 1024 * 1024 &&
                (uintmax_t)fsize < SIZE_MAX && fseek(f, 0, SEEK_SET) == 0) {
                json_text = malloc((size_t)fsize + 1);
                if (json_text) {
                    size_t bytes_read = fread(json_text, 1, (size_t)fsize, f);
                    if (bytes_read == (size_t)fsize) {
                        json_text[bytes_read] = '\0';
                    } else {
                        free(json_text);
                        json_text = NULL;
                    }
                }
            }
        }
        fclose(f);
    } else {
        CURL *curl = curl_easy_init();
        if (curl) {
            char *escaped = curl_easy_escape(curl, data->word, 0);
            char url[512];
            int url_len = escaped ? snprintf(url, sizeof(url),
                "https://en.wiktionary.org/api/rest_v1/page/definition/%s", escaped) : -1;
            if (escaped) curl_free(escaped);

            MemoryStruct chunk = { .memory = malloc(1), .size = 0 };
            if (chunk.memory) chunk.memory[0] = '\0';

            CURLcode res = CURLE_FAILED_INIT;
            if (url_len > 0 && (size_t)url_len < sizeof(url) && chunk.memory) {
                curl_easy_setopt(curl, CURLOPT_URL, url);
                curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteMemoryCallback);
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&chunk);
                curl_easy_setopt(curl, CURLOPT_USERAGENT, "a2-editor-dict-plugin/1.0");
                curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);

                res = curl_easy_perform(curl);
            }
            if (res == CURLE_OK && chunk.memory) {
                json_text = strdup(chunk.memory);
                if (json_text) {
                    FILE *cw = fopen(cache_path, "w");
                    if (cw) {
                        fputs(json_text, cw);
                        fclose(cw);
                    }
                }
            }
            free(chunk.memory);
            curl_easy_cleanup(curl);
        }
    }

    char result_file[512];
    int result_fd = a2_mkstemp("a2_dict", result_file, sizeof(result_file));
    FILE *rf = (result_fd >= 0) ? fdopen(result_fd, "w") : NULL;
    if (result_fd >= 0 && !rf) close(result_fd);
    if (!rf) {
        free(data);
        if (json_text) free(json_text);
        mark_dictionary_thread_finished();
        return NULL;
    }

    fprintf(rf, "======================================================================\n");
    fprintf(rf, " Wiktionary Definition: '%s'\n", data->word);
    fprintf(rf, "======================================================================\n\n");

    if (!json_text) {
        fprintf(rf, "Could not fetch definition for '%s' (network or word not found).\n", data->word);
    } else {
        json_error_t error;
        json_t *root = json_loads(json_text, 0, &error);
        free(json_text);

        if (root && json_is_object(root)) {
            json_t *lang_node = json_object_get(root, "en");
            if (lang_node && json_is_array(lang_node)) {
                size_t idx;
                json_t *entry;
                json_array_foreach(lang_node, idx, entry) {
                    const char *pos = json_string_value(json_object_get(entry, "partOfSpeech"));
                    if (pos) fprintf(rf, "[%s]\n", pos);
                    
                    json_t *defs = json_object_get(entry, "definitions");
                    if (json_is_array(defs)) {
                        size_t d_idx;
                        json_t *d_obj;
                        json_array_foreach(defs, d_idx, d_obj) {
                            if (d_idx >= 5) break;
                            const char *def_str = json_string_value(json_object_get(d_obj, "definition"));
                            if (def_str) {
                                char temp_def[1024];
                                strncpy(temp_def, def_str, sizeof(temp_def) - 1);
                                temp_def[sizeof(temp_def) - 1] = '\0';
                                strip_html_tags(temp_def);
                                fprintf(rf, "  - %s\n", temp_def);
                            }
                        }
                    }
                    fprintf(rf, "\n");
                }
            } else {
                fprintf(rf, "No definitions found for '%s'.\n", data->word);
            }
            json_decref(root);
        } else {
            if (root) json_decref(root);
            fprintf(rf, "Error parsing Wiktionary response for '%s'.\n", data->word);
        }
    }
    fclose(rf);

    pthread_mutex_lock(&g_dictionary_result_mutex);
    if (g_dictionary_result_ready) unlink(g_dictionary_result_path);
    snprintf(g_dictionary_result_path, sizeof(g_dictionary_result_path), "%s", result_file);
    snprintf(g_dictionary_result_word, sizeof(g_dictionary_result_word), "%s", data->word);
    g_dictionary_result_ready = true;
    g_dictionary_thread_finished = true;
    pthread_mutex_unlock(&g_dictionary_result_mutex);
    free(data);
    return NULL;
}

static void cmd_dict(EditorState *state, const char *args) {
    char word[128] = {0};
    if (args && strlen(args) > 0) {
        sscanf(args, "%127s", word);
    }

    if (word[0] == '\0') {
        g_api->set_status_msg(state, "Usage: :dict <word>");
        return;
    }

    if (g_dictionary_thread_active) {
        pthread_mutex_lock(&g_dictionary_result_mutex);
        bool finished = g_dictionary_thread_finished;
        pthread_mutex_unlock(&g_dictionary_result_mutex);
        if (!finished) {
            g_api->set_status_msg(state, "A Wiktionary lookup is already in progress.");
            return;
        }
        wait_for_dictionary_thread();
    }
    show_pending_dictionary_result(state);
    g_api->set_status_msg(state, "Looking up '%s' in Wiktionary...", word);

    DictFetchData *tdata = malloc(sizeof(DictFetchData));
    if (!tdata) {
        g_api->set_status_msg(state, "Wiktionary: Could not start lookup.");
        return;
    }
    snprintf(tdata->word, sizeof(tdata->word), "%s", word);

    pthread_mutex_lock(&g_dictionary_result_mutex);
    g_dictionary_thread_finished = false;
    pthread_mutex_unlock(&g_dictionary_result_mutex);
    if (pthread_create(&g_dictionary_thread, NULL, dictionary_fetch_thread, tdata) != 0) {
        free(tdata);
        mark_dictionary_thread_finished();
        g_api->set_status_msg(state, "Wiktionary: Could not start lookup.");
        return;
    }
    g_dictionary_thread_active = true;
}

static void cmd_spell(EditorState *state, const char *args) {
    char lang[32] = "en_US";
    if (args && strlen(args) > 0) {
        sscanf(args, "%31s", lang);
    }

    if (g_hunspell_handle) {
        Hunspell_destroy(g_hunspell_handle);
        g_hunspell_handle = NULL;
    }

    char aff_path[512], dic_path[512];
    const char *paths[] = {
        "/usr/share/hunspell/",
        "/usr/share/myspell/",
        "/usr/local/share/hunspell/",
        NULL
    };

    bool found = false;
    for (int i = 0; paths[i] != NULL; i++) {
        snprintf(aff_path, sizeof(aff_path), "%s%s.aff", paths[i], lang);
        snprintf(dic_path, sizeof(dic_path), "%s%s.dic", paths[i], lang);
        if (access(aff_path, F_OK) == 0 && access(dic_path, F_OK) == 0) {
            found = true;
            break;
        }
    }

    if (!found) {
        const char *home = getenv("HOME");
        if (home) {
            snprintf(aff_path, sizeof(aff_path), "%s/.config/a2/hunspell/%s.aff", home, lang);
            snprintf(dic_path, sizeof(dic_path), "%s/.config/a2/hunspell/%s.dic", home, lang);
            if (access(aff_path, F_OK) == 0 && access(dic_path, F_OK) == 0) {
                found = true;
            }
        }
    }

    if (!found) {
        g_api->set_status_msg(state, "Spell Checker: Dictionary '%s' not found. Use :spell-download %s", lang, lang);
        return;
    }

    g_hunspell_handle = Hunspell_create(aff_path, dic_path);
    if (g_hunspell_handle) {
        snprintf(g_current_spell_lang, sizeof(g_current_spell_lang), "%s", lang);
        g_api->set_status_msg(state, "Spell Checker: Loaded dictionary '%s'", lang);
    } else {
        g_api->set_status_msg(state, "Spell Checker: Failed to initialize Hunspell for '%s'", lang);
    }
}

static void cmd_spell_suggest(EditorState *state, const char *args) {
    char word[128] = {0};
    if (args && strlen(args) > 0) {
        sscanf(args, "%127s", word);
    }

    if (word[0] == '\0') {
        g_api->set_status_msg(state, "Usage: :spell-suggest <word>");
        return;
    }

    if (!g_hunspell_handle) {
        g_api->set_status_msg(state, "Spell Checker: No dictionary loaded. Use :spell <lang>");
        return;
    }

    int result = Hunspell_spell(g_hunspell_handle, word);
    if (result != 0) {
        g_api->set_status_msg(state, "Spell Checker: '%s' is spelled correctly!", word);
        return;
    }

    char **suggestions = NULL;
    int n_sug = Hunspell_suggest(g_hunspell_handle, &suggestions, word);

    char msg[512];
    int offset = snprintf(msg, sizeof(msg), "Suggestions for '%s': ", word);
    for (int i = 0; i < n_sug && i < 5; i++) {
        offset += snprintf(msg + offset, sizeof(msg) - offset, "%s%s", i > 0 ? ", " : "", suggestions[i]);
    }
    if (n_sug == 0) {
        snprintf(msg, sizeof(msg), "No suggestions found for '%s'", word);
    }

    g_api->set_status_msg(state, "%s", msg);
    if (suggestions) {
        Hunspell_free_list(g_hunspell_handle, &suggestions, n_sug);
    }
}

A2_PLUGIN_DEFINE_INFO(
    "Spell & Dictionary",
    "lucasplaygaemes",
    "1.0.0",
    "Orthography corrector with Hunspell and Wiktionary queries via Libcurl"
);

bool a2_plugin_init(const A2PluginAPI *api) {
    if (!api || api->api_version != A2_PLUGIN_API_VERSION) {
        return false;
    }
    g_api = api;

    g_api->register_command("dict", cmd_dict);
    g_api->register_command("wiktionary", cmd_dict);
    g_api->register_command("spell", cmd_spell);
    g_api->register_command("spellcheck", cmd_spell);
    g_api->register_command("spell-suggest", cmd_spell_suggest);
    g_api->register_event_hook(A2_EVENT_IDLE, on_editor_idle);

    curl_global_init(CURL_GLOBAL_DEFAULT);
    return true;
}

void a2_plugin_cleanup(void) {
    wait_for_dictionary_thread();
    pthread_mutex_lock(&g_dictionary_result_mutex);
    if (g_dictionary_result_ready) unlink(g_dictionary_result_path);
    g_dictionary_result_path[0] = '\0';
    g_dictionary_result_ready = false;
    pthread_mutex_unlock(&g_dictionary_result_mutex);
    if (g_hunspell_handle) {
        Hunspell_destroy(g_hunspell_handle);
        g_hunspell_handle = NULL;
    }
    curl_global_cleanup();
}
