#include "defs.h"
#include "app_init.h"
#include "fileio.h"
#include "direct_navigation.h"
#include "lsp_client.h"
#include "timer.h"
#include "settings.h"
#include "themes.h"
#include "logger.h"
#include "plugin_engine.h"
#include "project.h"
#include "window_management.h"
#include "editor_utils.h"

#include <libgen.h>
#include <unistd.h>

/* Kept here because the theme and terminal rendering code share this map. */
const int ansi_to_ncurses_map[16] = {
    COLOR_BLACK, COLOR_RED, COLOR_GREEN, COLOR_YELLOW,
    COLOR_BLUE, COLOR_MAGENTA, COLOR_CYAN, COLOR_WHITE,
    COLOR_BLACK,   // Bright Black (usually gray)
    COLOR_RED,     // Bright Red
    COLOR_GREEN,   // Bright Green
    COLOR_YELLOW,  // Bright Yellow
    COLOR_BLUE,    // Bright Blue
    COLOR_MAGENTA, // Bright Magenta
    COLOR_CYAN,    // Bright Cyan
    COLOR_WHITE    // Bright White
};

/* load_global_config() is implemented in settings.c but is not in settings.h. */
void load_global_config(void);

static void initialize_ncurses(void) {
    initscr(); cbreak(); noecho(); keypad(stdscr, TRUE);
    mousemask(ALL_MOUSE_EVENTS | REPORT_MOUSE_POSITION, NULL);
    mouseinterval(0);
    set_escdelay(25);
    start_color();

    // Tells ncurses to map the terminal's default colors to COLOR_WHITE and COLOR_BLACK
    assume_default_colors(COLOR_WHITE, COLOR_BLACK);

    // Editor color pairs (will now use COLOR_BLACK as a "transparent" background)
    init_pair(1, COLOR_BLACK, COLOR_BLUE);
    init_pair(2, COLOR_YELLOW, COLOR_BLACK);
    init_pair(3, COLOR_YELLOW, COLOR_BLACK);
    init_pair(4, COLOR_GREEN, COLOR_BLACK);
    init_pair(5, COLOR_BLUE, COLOR_BLACK);
    init_pair(6, COLOR_CYAN, COLOR_BLACK);
    init_pair(7, COLOR_MAGENTA, COLOR_BLACK);
    init_pair(8, COLOR_WHITE, COLOR_BLACK); // Default pair: white text, transparent background
    init_pair(9, COLOR_BLACK, COLOR_MAGENTA);
    init_pair(10, COLOR_GREEN, COLOR_BLACK);
    init_pair(11, COLOR_RED, COLOR_BLACK);
    init_pair(12, COLOR_BLACK, COLOR_YELLOW);

    // Color pairs for the terminal (will also use the "transparent" background)
    for (int i = 0; i < 16; i++) {
        init_pair(16 + i, ansi_to_ncurses_map[i], COLOR_BLACK);
    }

    bkgd(COLOR_PAIR(8));
}

static void initialize_executable_directory(const char *program_path) {
    char exe_path_buf[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", exe_path_buf, sizeof(exe_path_buf) - 1);

    if (len != -1) {
        exe_path_buf[len] = '\0';
        char *dir = dirname(exe_path_buf);
        if (dir) {
            strncpy(executable_dir, dir, PATH_MAX - 1);
            executable_dir[PATH_MAX - 1] = '\0';
        }
    } else if (program_path && realpath(program_path, exe_path_buf)) {
        char *dir = dirname(exe_path_buf);
        if (dir) {
            strncpy(executable_dir, dir, PATH_MAX - 1);
            executable_dir[PATH_MAX - 1] = '\0';
        }
    }
}

EditorState *app_initialize(const AppInitOptions *options) {
    if (!options) {
        return NULL;
    }

    initialize_executable_directory(options->program_path);
    start_work_timer();
    setlocale(LC_ALL, "");
    a2_log_init();

    if (g_headless_mode) {
        A2_LOG(LOG_INFO, TAG_CORE, "--- A2 Editor Started (HEADLESS MODE) ---");
    } else if (g_safe_mode) {
        A2_LOG(LOG_INFO, TAG_CORE, "--- A2 Editor Started (SAFE MODE) ---");
    } else {
        A2_LOG(LOG_INFO, TAG_CORE, "--- A2 Editor Started ---");
    }

    if (!g_headless_mode) {
        initialize_ncurses();
    }

    if (!g_safe_mode && !g_headless_mode) {
        load_global_config();
        load_custom_tasks();
    }

    reset_bindings_to_default();
    if (!g_headless_mode) {
        load_keybindings();
    }

    if (!g_safe_mode && !g_headless_mode) {
        char *default_theme_name = load_default_theme_name();
        bool theme_loaded = false;
        if (default_theme_name) {
            if (load_theme(default_theme_name)) {
                theme_loaded = true;
            }
            free(default_theme_name);
        }

        if (!theme_loaded) {
            load_theme("dark.theme");
        }
        apply_theme();
    }

    pthread_mutex_init(&global_grep_state.mutex, NULL);
    initialize_workspaces();

    if (!g_safe_mode && !g_headless_mode &&
        workspace_manager.num_workspaces > 0 && ACTIVE_WS->num_windows > 0) {
        plugin_engine_init(ACTIVE_WS->windows[0]->state);
    }

    if (!g_headless_mode) {
        project_startup_check();
    }

    if (workspace_manager.num_workspaces > 0 && ACTIVE_WS->num_windows > 0 &&
        ACTIVE_WS->windows[0]->state) {
        if (g_safe_mode) {
            editor_set_status_msg(ACTIVE_WS->windows[0]->state, "[SAFE MODE] Welcome to a2!");
        } else {
            editor_set_status_msg(ACTIVE_WS->windows[0]->state, "Welcome to a2!");
        }
    }

    // Automatically load macros on startup
    if (!g_safe_mode && !g_headless_mode) {
        load_macros(ACTIVE_WS->windows[0]->state);
    }

    EditorState *initial_state = ACTIVE_WS->windows[0]->state;
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) != NULL) {
        update_directory_access(initial_state, cwd);
    }

    if (options->target_filename) {
        load_file(initial_state, options->target_filename);

        if (!g_safe_mode && !g_headless_mode) {
            napms(100);
            lsp_initialize(initial_state);
            napms(500);
        }

        if (options->target_line > 0) {
            initial_state->cursor.line = options->target_line - 1;
            if (initial_state->cursor.line >= initial_state->buffer.num_lines) {
                initial_state->cursor.line = initial_state->buffer.num_lines - 1;
            }
            if (initial_state->cursor.line < 0) {
                initial_state->cursor.line = 0;
            }
            initial_state->cursor.ideal_col = 0;
            initial_state->view.top_line = initial_state->cursor.line;
        }
    }

    return initial_state;
}
