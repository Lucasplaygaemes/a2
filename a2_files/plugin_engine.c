#include "plugin_engine.h"
#include "screen_ui.h"
#include "window_management.h"
#include "others.h"
#include "logger.h"
#include "fileio.h"
#include "a2_tmp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <dlfcn.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <pwd.h>
#include <setjmp.h>
#include <signal.h>

#define MAX_PLUGINS 64
#define MAX_COMMANDS 128
#define MAX_HOOKS_PER_EVENT 32
#define MAX_PLUGIN_SETTINGS 256

typedef struct {
    char name[64];
    void (*cb)(EditorState *state, const char *args);
    int plugin_idx; // index into g_loaded_plugins, -1 if built-in
} RegisteredCommand;

typedef struct {
    void (*cb)(EditorState *state, void *event_data);
    int plugin_idx; // index into g_loaded_plugins, -1 if built-in
} RegisteredEventHook;

typedef struct {
    char plugin_name[64];   // Which plugin owns this setting
    char setting_name[64];  // Display name for the setting
    char description[128];  // Short description
    bool *value_ptr;        // Pointer to the actual bool variable (owned by plugin)
} PluginSettingBool;

typedef struct {
    char filename[128];
    char name[64];
    char author[64];
    char version[32];
    char description[128];
    uint32_t target_api_ver;
    void *handle;
} LoadedPlugin;

typedef struct {
    char filename[128];
    char reason[128];
} DisabledPlugin;

static LoadedPlugin g_loaded_plugins[MAX_PLUGINS];
static int g_num_plugins = 0;

static DisabledPlugin g_disabled_plugins[MAX_PLUGINS];
static int g_num_disabled_plugins = 0;

static RegisteredCommand g_commands[MAX_COMMANDS];
static int g_num_commands = 0;

static RegisteredEventHook g_event_hooks[A2_EVENT_MAX][MAX_HOOKS_PER_EVENT];
static int g_event_hook_counts[A2_EVENT_MAX];

// Global registry of plugin-registered bool settings
static PluginSettingBool g_plugin_settings[MAX_PLUGIN_SETTINGS];
static int g_num_plugin_settings = 0;

// Index of the plugin currently being initialized (for callback ownership tracking)
static int g_current_initializing_plugin_idx = -1;

static EditorState *g_current_editor_state = NULL;

// Crash recovery state for plugin isolation
static sigjmp_buf g_plugin_crash_jmp;
static volatile sig_atomic_t g_in_plugin_execution = 0;

static void plugin_crash_signal_handler(int sig) {
    if (g_in_plugin_execution) {
        g_in_plugin_execution = 0;
        siglongjmp(g_plugin_crash_jmp, sig);
    }
}

static void record_disabled_plugin(const char *filename, const char *reason) {
    if (g_num_disabled_plugins < MAX_PLUGINS) {
        a2_strlcpy(g_disabled_plugins[g_num_disabled_plugins].filename, filename, sizeof(g_disabled_plugins[g_num_disabled_plugins].filename));
        a2_strlcpy(g_disabled_plugins[g_num_disabled_plugins].reason, reason, sizeof(g_disabled_plugins[g_num_disabled_plugins].reason));
        g_num_disabled_plugins++;
    }
}

static void api_register_command(const char *name, void (*cb)(EditorState *state, const char *args)) {
    if (!name || !cb) return;
    if (g_num_commands >= MAX_COMMANDS) {
        A2_LOG(LOG_WARN, TAG_CORE, "Plugin API: Max commands reached (%d)", MAX_COMMANDS);
        return;
    }
    a2_strlcpy(g_commands[g_num_commands].name, name, sizeof(g_commands[g_num_commands].name));
    g_commands[g_num_commands].cb = cb;
    g_commands[g_num_commands].plugin_idx = g_current_initializing_plugin_idx;
    g_num_commands++;
    A2_LOG(LOG_INFO, TAG_CORE, "Plugin API: Registered command ':%s'", name);
}

static void api_register_keybinding(const char *seq, void (*cb)(EditorState *state)) {
    (void)seq;
    (void)cb;
}

static void api_register_event_hook(A2EventType event_type, void (*cb)(EditorState *state, void *event_data)) {
    if (event_type < 0 || event_type >= A2_EVENT_MAX || !cb) return;
    int count = g_event_hook_counts[event_type];
    if (count >= MAX_HOOKS_PER_EVENT) {
        A2_LOG(LOG_WARN, TAG_CORE, "Plugin API: Max hooks reached for event %d", event_type);
        return;
    }
    g_event_hooks[event_type][count].cb = cb;
    g_event_hooks[event_type][count].plugin_idx = g_current_initializing_plugin_idx;
    g_event_hook_counts[event_type]++;
    A2_LOG(LOG_INFO, TAG_CORE, "Plugin API: Registered event hook for event %d", event_type);
}

static void api_create_new_window(const char *filename) {
    create_new_window(filename);
}

static void api_set_status_msg(EditorState *state, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    char buf[512];
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    EditorState *st = state ? state : g_current_editor_state;
    if (st) {
        editor_set_status_msg(st, "%s", buf);
    }
}

static bool api_ui_ask_input(const char *prompt, char *buffer, int max_len) {
    return ui_ask_input(prompt, buffer, max_len);
}

static bool api_ui_confirm(const char *prompt) {
    return ui_confirm(prompt);
}

static void api_display_output_screen(const char *title, const char *filepath) {
    display_output_screen(title, filepath);
}

static void api_reload_file(EditorState *state) {
    EditorState *st = state ? state : g_current_editor_state;
    if (st) {
        editor_reload_file(st);
    }
}

static void api_register_plugin_setting_bool(const char *plugin_name, const char *setting_name, bool *value_ptr, const char *description) {
    if (!plugin_name || !setting_name || !value_ptr) return;
    if (g_num_plugin_settings >= MAX_PLUGIN_SETTINGS) {
        A2_LOG(LOG_WARN, TAG_CORE, "Plugin API: Max plugin settings reached (%d)", MAX_PLUGIN_SETTINGS);
        return;
    }
    PluginSettingBool *s = &g_plugin_settings[g_num_plugin_settings];
    strncpy(s->plugin_name, plugin_name, sizeof(s->plugin_name) - 1);
    strncpy(s->setting_name, setting_name, sizeof(s->setting_name) - 1);
    strncpy(s->description, description ? description : "", sizeof(s->description) - 1);
    s->value_ptr = value_ptr;
    g_num_plugin_settings++;
    A2_LOG(LOG_INFO, TAG_CORE, "Plugin API: Registered setting '%s' for plugin '%s'", setting_name, plugin_name);
}

static void api_create_terminal_window(char *const argv[]) {
    create_generic_terminal_window(argv);
}

static void api_save_plugin_settings(void) {
    const char *home = getenv("HOME");
    if (!home) return;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/.a2/plugin_settings.txt", home);
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < g_num_plugin_settings; i++) {
        fprintf(f, "%s|%s|%d\n", g_plugin_settings[i].plugin_name, g_plugin_settings[i].setting_name, *(g_plugin_settings[i].value_ptr) ? 1 : 0);
    }
    fclose(f);
}

static A2PluginAPI g_plugin_api = {
    .api_version = A2_PLUGIN_API_VERSION,
    .register_command = api_register_command,
    .register_keybinding = api_register_keybinding,
    .register_event_hook = api_register_event_hook,
    .create_new_window = api_create_new_window,
    .set_status_msg = api_set_status_msg,
    .ui_ask_input = api_ui_ask_input,
    .ui_confirm = api_ui_confirm,
    .display_output_screen = api_display_output_screen,
    .reload_file = api_reload_file,
    .register_plugin_setting_bool = api_register_plugin_setting_bool,
    .create_terminal_window = api_create_terminal_window,
    .save_plugin_settings = api_save_plugin_settings
};

// Persist the list of user-disabled plugin filenames to disk
static void save_disabled_plugins_list(void) {
    const char *home = getenv("HOME");
    if (!home) return;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/.a2/disabled_plugins.txt", home);
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (volatile int i = 0; i < g_num_plugins; i++) {
        if (!g_loaded_plugins[i].handle) {
            fprintf(f, "%s\n", g_loaded_plugins[i].filename);
        }
    }
    fclose(f);
}

// Load the list and disable any matching plugins at startup
static void load_disabled_plugins_list(void) {
    const char *home = getenv("HOME");
    if (!home) return;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/.a2/disabled_plugins.txt", home);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = '\0';
        if (!line[0]) continue;
        for (volatile int i = 0; i < g_num_plugins; i++) {
            if (strcmp(g_loaded_plugins[i].filename, line) == 0 && g_loaded_plugins[i].handle) {
                // Disable without calling cleanup (was disabled by user choice)
                dlclose(g_loaded_plugins[i].handle);
                g_loaded_plugins[i].handle = NULL;
                A2_LOG(LOG_INFO, TAG_CORE, "Startup: Plugin %s is user-disabled, skipping.", line);
                break;
            }
        }
    }
    fclose(f);
}

static void load_plugin_settings(void) {
    const char *home = getenv("HOME");
    if (!home) return;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/.a2/plugin_settings.txt", home);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = '\0';
        char *plugin = strtok(line, "|");
        char *setting = strtok(NULL, "|");
        char *val_str = strtok(NULL, "|");
        if (plugin && setting && val_str) {
            int val = atoi(val_str);
            for (int i = 0; i < g_num_plugin_settings; i++) {
                if (strcmp(g_plugin_settings[i].plugin_name, plugin) == 0 &&
                    strcmp(g_plugin_settings[i].setting_name, setting) == 0) {
                    *(g_plugin_settings[i].value_ptr) = (val != 0);
                    break;
                }
            }
        }
    }
    fclose(f);
}

void plugin_engine_init(EditorState *state) {
    g_current_editor_state = state;
    g_num_plugins = 0;
    g_num_disabled_plugins = 0;
    g_num_commands = 0;
    memset(g_event_hook_counts, 0, sizeof(g_event_hook_counts));

    char plugin_dir[PATH_MAX];
    const char *home = getenv("HOME");
    if (!home) {
        struct passwd *pw = getpwuid(getuid());
        if (pw) home = pw->pw_dir;
    }
    if (!home) home = ".";

    snprintf(plugin_dir, sizeof(plugin_dir), "%s/.a2/plugins", home);
    mkdir(plugin_dir, 0755);

    DIR *dir = opendir(plugin_dir);
    if (!dir) {
        A2_LOG(LOG_WARN, TAG_CORE, "Could not open plugins dir: %s", plugin_dir);
        return;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_type == DT_REG || entry->d_type == DT_UNKNOWN || entry->d_type == DT_LNK) {
            char *ext = strrchr(entry->d_name, '.');
            if (ext && strcmp(ext, ".so") == 0) {
                char fullpath[PATH_MAX];
                a2_path_join(fullpath, sizeof(fullpath), plugin_dir, entry->d_name);

                void *handle = dlopen(fullpath, RTLD_NOW | RTLD_GLOBAL);
                if (!handle) {
                    char err_msg[128];
                    snprintf(err_msg, sizeof(err_msg), "dlopen error: %s", dlerror());
                    A2_LOG(LOG_ERROR, TAG_CORE, "Failed to load plugin %s: %s", entry->d_name, err_msg);
                    record_disabled_plugin(entry->d_name, err_msg);
                    continue;
                }

                // Temporary signal handlers to catch crashes during plugin initialization
                struct sigaction sa, old_sa_segv, old_sa_ill, old_sa_fpe, old_sa_abrt;
                memset(&sa, 0, sizeof(sa));
                sa.sa_handler = plugin_crash_signal_handler;
                sigemptyset(&sa.sa_mask);
                sa.sa_flags = 0;

                sigaction(SIGSEGV, &sa, &old_sa_segv);
                sigaction(SIGILL, &sa, &old_sa_ill);
                sigaction(SIGFPE, &sa, &old_sa_fpe);
                sigaction(SIGABRT, &sa, &old_sa_abrt);

                g_in_plugin_execution = 1;
                int crash_sig = sigsetjmp(g_plugin_crash_jmp, 1);

                if (crash_sig == 0) {
                    // 1. Version & Metadata Handshake via a2_plugin_get_info
                    A2PluginGetInfoFunc get_info_fn = (A2PluginGetInfoFunc)dlsym(handle, "a2_plugin_get_info");
                    const A2PluginInfo *info = get_info_fn ? get_info_fn() : NULL;

                    if (info) {
                        if (info->target_api_ver != A2_PLUGIN_API_VERSION) {
                            char err_msg[128];
                            snprintf(err_msg, sizeof(err_msg), "Target API v%u is incompatible with Editor API v%u",
                                     info->target_api_ver, A2_PLUGIN_API_VERSION);
                            A2_LOG(LOG_ERROR, TAG_CORE, "Plugin %s: %s", entry->d_name, err_msg);
                            record_disabled_plugin(entry->d_name, err_msg);
                            dlclose(handle);
                            g_in_plugin_execution = 0;
                            sigaction(SIGSEGV, &old_sa_segv, NULL);
                            sigaction(SIGILL, &old_sa_ill, NULL);
                            sigaction(SIGFPE, &old_sa_fpe, NULL);
                            sigaction(SIGABRT, &old_sa_abrt, NULL);
                            continue;
                        }
                    }

                    // 2. Initialization via a2_plugin_init
                    A2PluginInitFunc init_fn = (A2PluginInitFunc)dlsym(handle, "a2_plugin_init");
                    if (!init_fn) {
                        char err_msg[128] = "Missing required symbol 'a2_plugin_init'";
                        A2_LOG(LOG_ERROR, TAG_CORE, "Plugin %s %s", entry->d_name, err_msg);
                        record_disabled_plugin(entry->d_name, err_msg);
                        dlclose(handle);
                        g_in_plugin_execution = 0;
                        sigaction(SIGSEGV, &old_sa_segv, NULL);
                        sigaction(SIGILL, &old_sa_ill, NULL);
                        sigaction(SIGFPE, &old_sa_fpe, NULL);
                        sigaction(SIGABRT, &old_sa_abrt, NULL);
                        continue;
                    }

                    // Set the current plugin index so api_register_* can tag callbacks
                    g_current_initializing_plugin_idx = g_num_plugins;
                    bool success = init_fn(&g_plugin_api);
                    g_current_initializing_plugin_idx = -1;
                    




                    if (!success) {
                        char err_msg[128] = "a2_plugin_init returned false";
                        A2_LOG(LOG_WARN, TAG_CORE, "Plugin %s %s", entry->d_name, err_msg);
                        record_disabled_plugin(entry->d_name, err_msg);
                        dlclose(handle);
                        g_in_plugin_execution = 0;
                        sigaction(SIGSEGV, &old_sa_segv, NULL);
                        sigaction(SIGILL, &old_sa_ill, NULL);
                        sigaction(SIGFPE, &old_sa_fpe, NULL);
                        sigaction(SIGABRT, &old_sa_abrt, NULL);
                        continue;
                    }

                    if (g_num_plugins < MAX_PLUGINS) {
                        LoadedPlugin *p = &g_loaded_plugins[g_num_plugins];
                        a2_strlcpy(p->filename, entry->d_name, sizeof(p->filename));
                        a2_strlcpy(p->name, info && info->name ? info->name : entry->d_name, sizeof(p->name));
                        a2_strlcpy(p->author, info && info->author ? info->author : "Unknown", sizeof(p->author));
                        a2_strlcpy(p->version, info && info->version ? info->version : "1.0.0", sizeof(p->version));
                        a2_strlcpy(p->description, info && info->description ? info->description : "", sizeof(p->description));
                        p->target_api_ver = info ? info->target_api_ver : A2_PLUGIN_API_VERSION;
                        p->handle = handle;
                        g_num_plugins++;
                        A2_LOG(LOG_INFO, TAG_CORE, "Successfully loaded plugin: %s [%s v%s by %s] (API v%u)",
                               entry->d_name, p->name, p->version, p->author, p->target_api_ver);
                    }
                } else {
                    // CRASH PREVENTED IN PLUGIN INIT!
                    const char *sig_name = strsignal(crash_sig);
                    char err_msg[128];
                    snprintf(err_msg, sizeof(err_msg), "CRASH PREVENTED: Signal %d (%s) during init",
                             crash_sig, sig_name ? sig_name : "Fatal");
                    A2_LOG(LOG_ERROR, TAG_CORE, "Plugin %s %s", entry->d_name, err_msg);
                    record_disabled_plugin(entry->d_name, err_msg);
                    dlclose(handle);
                }

                g_in_plugin_execution = 0;
                sigaction(SIGSEGV, &old_sa_segv, NULL);
                sigaction(SIGILL, &old_sa_ill, NULL);
                sigaction(SIGFPE, &old_sa_fpe, NULL);
                sigaction(SIGABRT, &old_sa_abrt, NULL);
            }
        }
    }
    closedir(dir);
    load_disabled_plugins_list();
    load_plugin_settings();
}

void plugin_engine_cleanup(void) {
    for (volatile int i = 0; i < g_num_plugins; i++) {
        if (g_loaded_plugins[i].handle) {
            void (*cleanup_fn)(void) = (void (*)(void))dlsym(g_loaded_plugins[i].handle, "a2_plugin_cleanup");
            if (cleanup_fn) {
                struct sigaction sa, old_sa_segv, old_sa_ill, old_sa_fpe, old_sa_abrt;
                memset(&sa, 0, sizeof(sa));
                sa.sa_handler = plugin_crash_signal_handler;
                sigemptyset(&sa.sa_mask);
                sa.sa_flags = 0;

                sigaction(SIGSEGV, &sa, &old_sa_segv);
                sigaction(SIGILL, &sa, &old_sa_ill);
                sigaction(SIGFPE, &sa, &old_sa_fpe);
                sigaction(SIGABRT, &sa, &old_sa_abrt);

                g_in_plugin_execution = 1;
                if (sigsetjmp(g_plugin_crash_jmp, 1) == 0) {
                    cleanup_fn();
                }
                g_in_plugin_execution = 0;
                sigaction(SIGSEGV, &old_sa_segv, NULL);
                sigaction(SIGILL, &old_sa_ill, NULL);
                sigaction(SIGFPE, &old_sa_fpe, NULL);
                sigaction(SIGABRT, &old_sa_abrt, NULL);
            }
            dlclose(g_loaded_plugins[i].handle);
            g_loaded_plugins[i].handle = NULL;
        }
    }
    g_num_plugins = 0;
    g_num_disabled_plugins = 0;
    g_num_commands = 0;
}

bool plugin_engine_dispatch_command(EditorState *state, const char *cmd, const char *args) {
    if (!cmd) return false;
    for (volatile int i = 0; i < g_num_commands; i++) {
        if (strcmp(g_commands[i].name, cmd) == 0) {
            if (g_commands[i].cb) {
                struct sigaction sa, old_sa_segv, old_sa_ill, old_sa_fpe, old_sa_abrt;
                memset(&sa, 0, sizeof(sa));
                sa.sa_handler = plugin_crash_signal_handler;
                sigemptyset(&sa.sa_mask);
                sa.sa_flags = 0;

                sigaction(SIGSEGV, &sa, &old_sa_segv);
                sigaction(SIGILL, &sa, &old_sa_ill);
                sigaction(SIGFPE, &sa, &old_sa_fpe);
                sigaction(SIGABRT, &sa, &old_sa_abrt);

                g_in_plugin_execution = 1;
                int crash_sig = sigsetjmp(g_plugin_crash_jmp, 1);

                if (crash_sig == 0) {
                    g_commands[i].cb(state, args ? args : "");
                } else {
                    const char *sig_name = strsignal(crash_sig);
                    A2_LOG(LOG_ERROR, TAG_CORE, "CRASH PREVENTED: Command :%s triggered signal %d (%s)!",
                           cmd, crash_sig, sig_name ? sig_name : "Fatal");
                    editor_set_status_msg(state, "CRASH PREVENTED: Command :%s caused signal %d (%s)",
                                          cmd, crash_sig, sig_name ? sig_name : "Fatal");
                }

                g_in_plugin_execution = 0;
                sigaction(SIGSEGV, &old_sa_segv, NULL);
                sigaction(SIGILL, &old_sa_ill, NULL);
                sigaction(SIGFPE, &old_sa_fpe, NULL);
                sigaction(SIGABRT, &old_sa_abrt, NULL);
                return true;
            }
        }
    }
    return false;
}

void plugin_engine_trigger_event(EditorState *state, A2EventType event_type, void *event_data) {
    if (event_type < 0 || event_type >= A2_EVENT_MAX) return;
    int count = g_event_hook_counts[event_type];
    for (int i = 0; i < count; i++) {
        if (g_event_hooks[event_type][i].cb) {
            struct sigaction sa, old_sa_segv, old_sa_ill, old_sa_fpe, old_sa_abrt;
            memset(&sa, 0, sizeof(sa));
            sa.sa_handler = plugin_crash_signal_handler;
            sigemptyset(&sa.sa_mask);
            sa.sa_flags = 0;

            sigaction(SIGSEGV, &sa, &old_sa_segv);
            sigaction(SIGILL, &sa, &old_sa_ill);
            sigaction(SIGFPE, &sa, &old_sa_fpe);
            sigaction(SIGABRT, &sa, &old_sa_abrt);

            g_in_plugin_execution = 1;
            if (sigsetjmp(g_plugin_crash_jmp, 1) == 0) {
                g_event_hooks[event_type][i].cb(state, event_data);
            } else {
                A2_LOG(LOG_ERROR, TAG_CORE, "CRASH PREVENTED: Event hook %d triggered fatal signal!", event_type);
            }

            g_in_plugin_execution = 0;
            sigaction(SIGSEGV, &old_sa_segv, NULL);
            sigaction(SIGILL, &old_sa_ill, NULL);
            sigaction(SIGFPE, &old_sa_fpe, NULL);
            sigaction(SIGABRT, &old_sa_abrt, NULL);
        }
    }
}

void plugin_engine_list_plugins(EditorState *state) {
    char tmp_file[PATH_MAX];
    int tmp_fd = a2_mkstemp("a2_plugins_registry", tmp_file, sizeof(tmp_file));
    FILE *f = (tmp_fd >= 0) ? fdopen(tmp_fd, "w") : NULL;
    if (!f) {
        if (tmp_fd >= 0) close(tmp_fd);
        editor_set_status_msg(state, "Failed to create plugins report file.");
        return;
    }

    fprintf(f, "======================================================================\n");
    fprintf(f, "                  A2 PLUGIN MANAGER & REGISTRY                        \n");
    fprintf(f, "======================================================================\n\n");

    fprintf(f, "ACTIVE PLUGINS (%d Loaded):\n", g_num_plugins);
    fprintf(f, "----------------------------------------------------------------------\n");

    if (g_num_plugins == 0) {
        fprintf(f, "  (No active plugins loaded from ~/.a2/plugins/)\n\n");
    } else {
        for (volatile int i = 0; i < g_num_plugins; i++) {
            LoadedPlugin *p = &g_loaded_plugins[i];
            fprintf(f, "  [%d] %s v%s\n", i + 1, p->name, p->version);
            fprintf(f, "      • Author:      %s\n", p->author);
            fprintf(f, "      • Target API:  v%u (Current Editor API: v%u)\n", p->target_api_ver, A2_PLUGIN_API_VERSION);
            fprintf(f, "      • Binary:      ~/.a2/plugins/%s\n", p->filename);
            if (p->description[0] != '\0') {
                fprintf(f, "      • Description: %s\n", p->description);
            }
            fprintf(f, "\n");
        }
    }

    if (g_num_disabled_plugins > 0) {
        fprintf(f, "DISABLED / INCOMPATIBLE PLUGINS (%d):\n", g_num_disabled_plugins);
        fprintf(f, "----------------------------------------------------------------------\n");
        for (int i = 0; i < g_num_disabled_plugins; i++) {
            fprintf(f, "  • %s\n", g_disabled_plugins[i].filename);
            fprintf(f, "    Reason: %s\n\n", g_disabled_plugins[i].reason);
        }
    }

    fprintf(f, "REGISTERED DYNAMIC COMMANDS (%d Total):\n", g_num_commands);
    fprintf(f, "----------------------------------------------------------------------\n");
    if (g_num_commands == 0) {
        fprintf(f, "  (No dynamic commands registered)\n\n");
    } else {
        int col = 0;
        for (volatile int i = 0; i < g_num_commands; i++) {
            fprintf(f, "  :%-20s", g_commands[i].name);
            col++;
            if (col % 3 == 0) {
                fprintf(f, "\n");
            }
        }
        if (col % 3 != 0) {
            fprintf(f, "\n");
        }
        fprintf(f, "\n");
    }

    fprintf(f, "======================================================================\n");
    fprintf(f, " Press 'q' or 'Alt+X' to close this window split.\n");
    fprintf(f, "======================================================================\n");

    fclose(f);

    display_output_screen("--- A2 Plugin Manager ---", tmp_file);
}

int plugin_engine_get_loaded_count(void) {
    return g_num_plugins;
}

bool plugin_engine_get_plugin_info(int idx, char *name_out, size_t name_size, bool *is_enabled) {
    if (idx < 0 || idx >= g_num_plugins) return false;
    if (name_out && name_size > 0) {
        const char *display_name = g_loaded_plugins[idx].name[0] ? g_loaded_plugins[idx].name : g_loaded_plugins[idx].filename;
        strncpy(name_out, display_name, name_size - 1);
        name_out[name_size - 1] = '\0';
    }
    if (is_enabled) {
        *is_enabled = (g_loaded_plugins[idx].handle != NULL);
    }
    return true;
}




// Null-out all commands and hooks registered by this plugin index to prevent
// use-after-free crashes after dlclose.
static void plugin_engine_unregister_callbacks(int plugin_idx) {
    // Commands: compact the array, removing entries owned by this plugin
    int write = 0;
    for (volatile int i = 0; i < g_num_commands; i++) {
        if (g_commands[i].plugin_idx != plugin_idx) {
            if (write != i) g_commands[write] = g_commands[i];
            write++;
        }
    }
    g_num_commands = write;

    // Event hooks: null-out entries owned by this plugin
    for (int e = 0; e < A2_EVENT_MAX; e++) {
        int w = 0;
        for (int i = 0; i < g_event_hook_counts[e]; i++) {
            if (g_event_hooks[e][i].plugin_idx != plugin_idx) {
                if (w != i) g_event_hooks[e][w] = g_event_hooks[e][i];
                w++;
            }
        }
        g_event_hook_counts[e] = w;
    }

    // Plugin settings: remove entries owned by this plugin
    int sw = 0;
    for (int i = 0; i < g_num_plugin_settings; i++) {
        // Match by plugin name since settings use the name string
        char pname[64];
        if (plugin_idx >= 0 && plugin_idx < g_num_plugins) {
            strncpy(pname, g_loaded_plugins[plugin_idx].name[0] ?
                    g_loaded_plugins[plugin_idx].name :
                    g_loaded_plugins[plugin_idx].filename, sizeof(pname) - 1);
            pname[sizeof(pname)-1] = '\0';
        } else {
            break;
        }
        if (strcmp(g_plugin_settings[i].plugin_name, pname) != 0) {
            if (sw != i) g_plugin_settings[sw] = g_plugin_settings[i];
            sw++;
        }
    }
    g_num_plugin_settings = sw;

    A2_LOG(LOG_INFO, TAG_CORE, "Unregistered all callbacks for plugin idx %d", plugin_idx);
}

void plugin_engine_toggle_plugin(int idx) {
    if (idx < 0 || idx >= g_num_plugins) return;
    if (g_loaded_plugins[idx].handle) {
        // Disabling: unregister callbacks FIRST (before dlclose!), then call cleanup, then close
        plugin_engine_unregister_callbacks(idx);
        void (*cleanup_fn)(void) = (void (*)(void))dlsym(g_loaded_plugins[idx].handle, "a2_plugin_cleanup");
        if (cleanup_fn) cleanup_fn();
        dlclose(g_loaded_plugins[idx].handle);
        g_loaded_plugins[idx].handle = NULL;
        save_disabled_plugins_list();
    } else {
        // Re-enabling: reload and re-initialize the plugin
        char path[256];
        const char *home = getenv("HOME");
        if (!home) {
            struct passwd *pw = getpwuid(getuid());
            if (pw) home = pw->pw_dir;
        }
        if (!home) return;
        snprintf(path, sizeof(path), "%s/.a2/plugins/%s", home, g_loaded_plugins[idx].filename);
        void *handle = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
        if (!handle) {
            A2_LOG(LOG_ERROR, TAG_CORE, "Toggle: Failed to reload plugin %s: %s", g_loaded_plugins[idx].filename, dlerror());
            return;
        }
        // Check API version
        A2PluginGetInfoFunc get_info_fn = (A2PluginGetInfoFunc)dlsym(handle, "a2_plugin_get_info");
        const A2PluginInfo *info = get_info_fn ? get_info_fn() : NULL;
        if (info && info->target_api_ver != A2_PLUGIN_API_VERSION) {
            A2_LOG(LOG_ERROR, TAG_CORE, "Toggle: Plugin %s API mismatch (v%u vs v%u)", g_loaded_plugins[idx].filename, info->target_api_ver, A2_PLUGIN_API_VERSION);
            dlclose(handle);
            return;
        }
        // Re-initialize
        A2PluginInitFunc init_fn = (A2PluginInitFunc)dlsym(handle, "a2_plugin_init");
        if (!init_fn || !init_fn(&g_plugin_api)) {
            A2_LOG(LOG_ERROR, TAG_CORE, "Toggle: Plugin %s init failed on re-enable", g_loaded_plugins[idx].filename);
            dlclose(handle);
            return;
        }
        g_loaded_plugins[idx].handle = handle;
        A2_LOG(LOG_INFO, TAG_CORE, "Toggle: Plugin %s re-enabled successfully", g_loaded_plugins[idx].filename);
        save_disabled_plugins_list();
    }
}

// --- Plugin Settings Accessors ---

int plugin_engine_get_settings_count_for(const char *plugin_name) {
    if (!plugin_name) return 0;
    int count = 0;
    for (int i = 0; i < g_num_plugin_settings; i++) {
        if (strcmp(g_plugin_settings[i].plugin_name, plugin_name) == 0) count++;
    }
    return count;
}

bool plugin_engine_get_setting_bool(const char *plugin_name, int setting_idx,
    char *name_out, size_t name_size,
    char *desc_out, size_t desc_size,
    bool *value_out) {
    if (!plugin_name) return false;
    int count = 0;
    for (int i = 0; i < g_num_plugin_settings; i++) {
        if (strcmp(g_plugin_settings[i].plugin_name, plugin_name) == 0) {
            if (count == setting_idx) {
                if (name_out && name_size > 0) {
                    strncpy(name_out, g_plugin_settings[i].setting_name, name_size - 1);
                    name_out[name_size - 1] = '\0';
                }
                if (desc_out && desc_size > 0) {
                    strncpy(desc_out, g_plugin_settings[i].description, desc_size - 1);
                    desc_out[desc_size - 1] = '\0';
                }
                if (value_out && g_plugin_settings[i].value_ptr) {
                    *value_out = *g_plugin_settings[i].value_ptr;
                }
                return true;
            }
            count++;
        }
    }
    return false;
}

void plugin_engine_toggle_setting_bool(const char *plugin_name, int setting_idx) {
    if (!plugin_name) return;
    int count = 0;
    for (int i = 0; i < g_num_plugin_settings; i++) {
        if (strcmp(g_plugin_settings[i].plugin_name, plugin_name) == 0) {
            if (count == setting_idx) {
                if (g_plugin_settings[i].value_ptr) {
                    *g_plugin_settings[i].value_ptr = !*g_plugin_settings[i].value_ptr;
                    api_save_plugin_settings();
                }
                return;
            }
            count++;
        }
    }
}
