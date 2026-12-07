#include "defs.h"
#include "event_loop.h"
#include "editor_debounce.h"
#include "input_dispatch.h"
#include "screen_ui.h"
#include "window_management.h"
#include "fileio.h"
#include "direct_navigation.h"
#include "command_execution.h"
#include "others.h"
#include "lsp_client.h"
#include "timer.h"
#include "explorer.h"
#include "themes.h"
#include "diff.h"
#include "spell.h"
#include "base64.h"
#include "settings.h"
#include "logger.h"
#include "lsp_watchdog.h"
#include "plugin_engine.h"
#include "headless.h"
#include "io_utils.h"


#include <locale.h>
#include <libgen.h> // For dirname()
#include <limits.h> // For PATH_MAX
#include <unistd.h> // For getcwd()
#include <errno.h>      // For the errno variable
#include <signal.h>
#include <locale.h>
#include <sys/select.h>
#include <sys/wait.h> 
#include <pthread.h>
#include <ctype.h>

#include "project.h"
#include "local_history.h"

void create_new_empty_workspace();
void load_global_config();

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

void inicializar_ncurses() {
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

bool g_safe_mode = false;

void emergency_crash_handler(int sig) {
    if (!g_headless_mode) {
        endwin();
    }
    fprintf(stderr, "\n[CRITICAL ERROR] a2 crashed (Signal %d). Entering emergency recovery...\n", sig);
    if (workspace_manager.num_workspaces > 0) {
        for (int i = 0; i < workspace_manager.num_workspaces; i++) {
            Workspace *ws = workspace_manager.workspaces[i];
            for (int j = 0; j < ws->num_windows; j++) {
                EditorWindow *jw = ws->windows[j];
                if (jw->type == WINDOW_TYPE_EDITOR && jw->state && jw->state->buffer.is_dirty) {
                    char backup_name[PATH_MAX];
                    snprintf(backup_name, PATH_MAX, "%s.crash_backup", jw->state->buffer.filename);
                    FILE *f = fopen(backup_name, "w");
                    if (f) {
                        for (int k = 0; k < jw->state->buffer.num_lines; k++) {
                            if (jw->state->buffer.lines[k]) {
                                fprintf(f, "%s\n", jw->state->buffer.lines[k]);
                            }
                        }
                        fclose(f);
                        fprintf(stderr, "-> Saved backup of %s in %s\n", jw->state->buffer.filename, backup_name);
                    }
                }
            }
        }
    }
    fprintf(stderr, "Recovery completed. Editor terminated to prevent data loss.\n");
    exit(1);
}

static void print_usage(const char *prog_name) {
    printf("a2 - Modal Terminal Text Editor\n");
    printf("Usage: %s [OPTIONS] [FILE] [LINE]\n\n", prog_name);
    printf("Options:\n");
    printf("  -h, --help            Show this help message and exit\n");
    printf("  -v, --version         Show version and build information\n");
    printf("  -s, --safe            Start in safe mode (disables plugins and user configs)\n");
    printf("  -H, --headless        Run in headless mode without GUI/ncurses\n");
    printf("  -c, --eval <command>  Execute a ':' command in headless mode\n");
    printf("      --dump            Dump buffer content to stdout and exit\n\n");
    printf("Commands inside the editor:\n");
    printf("  :guide           Open the starter guide\n");
    printf("  :about           Show editor details and license\n");
    printf("  Alt+T            Command palette\n");
    printf("  Alt+F            Fuzzy file finder\n");
}

static void print_version(void) {
    printf("a2 text editor\n");
    printf("License: GNU GPL version 2 only <https://www.gnu.org/licenses/old-licenses/gpl-2.0.html>\n");
    printf("Features: LSP client, libvterm terminal, dynamic plugins, syntax highlighting, headless mode\n");
}

int main(int argc, char *argv[]) {
    signal(SIGSEGV, emergency_crash_handler);
    signal(SIGILL, emergency_crash_handler);
    signal(SIGABRT, emergency_crash_handler);
    signal(SIGPIPE, SIG_IGN); // Ignore SIGPIPE to avoid crashing when LSP server is missing/dies

    char exe_path_buf[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", exe_path_buf, sizeof(exe_path_buf) - 1);
    if (len != -1) {
        exe_path_buf[len] = '\0';
        char* dir = dirname(exe_path_buf);
        if (dir) {
            strncpy(executable_dir, dir, PATH_MAX - 1);
            executable_dir[PATH_MAX - 1] = '\0';
        }
    } else {
        if (realpath(argv[0], exe_path_buf)) {
            char* dir = dirname(exe_path_buf);
            if (dir) {
                strncpy(executable_dir, dir, PATH_MAX - 1);
                executable_dir[PATH_MAX - 1] = '\0';
            }
        }
    }

    start_work_timer();
    setlocale(LC_ALL, "");
    a2_log_init();
    
    #define MAX_HEADLESS_CMDS 64
    char *headless_cmds[MAX_HEADLESS_CMDS];
    int headless_cmd_count = 0;
    bool dump_mode = false;
    const char *target_filename = NULL;
    int target_line = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            print_version();
            return 0;
        } else if (strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--safe") == 0 || strcmp(argv[i], "--safe-mode") == 0) {
            g_safe_mode = true;
        } else if (strcmp(argv[i], "-H") == 0 || strcmp(argv[i], "--headless") == 0) {
            g_headless_mode = true;
        } else if (strcmp(argv[i], "--dump") == 0) {
            dump_mode = true;
            g_headless_mode = true;
        } else if ((strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--eval") == 0) && i + 1 < argc) {
            if (headless_cmd_count < MAX_HEADLESS_CMDS) {
                headless_cmds[headless_cmd_count++] = argv[++i];
            }
            g_headless_mode = true;
        } else if (argv[i][0] != '-') {
            if (!target_filename) {
                target_filename = argv[i];
            } else if (target_line == 0) {
                target_line = atoi(argv[i]);
            }
        }
    }

    if (g_headless_mode) {
        A2_LOG(LOG_INFO, TAG_CORE, "--- A2 Editor Started (HEADLESS MODE) ---");
    } else if (g_safe_mode) {
        A2_LOG(LOG_INFO, TAG_CORE, "--- A2 Editor Started (SAFE MODE) ---");
    } else {
        A2_LOG(LOG_INFO, TAG_CORE, "--- A2 Editor Started ---");
    }
    
    if (!g_headless_mode) {
        inicializar_ncurses();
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

    if (!g_safe_mode && !g_headless_mode && workspace_manager.num_workspaces > 0 && ACTIVE_WS->num_windows > 0) {
        plugin_engine_init(ACTIVE_WS->windows[0]->state);
    }

    if (!g_headless_mode) {
        project_startup_check();
    }

    if (workspace_manager.num_workspaces > 0 && ACTIVE_WS->num_windows > 0 && ACTIVE_WS->windows[0]->state) {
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

    if (target_filename) {
        load_file(initial_state, target_filename);

        if (!g_safe_mode && !g_headless_mode) {
            napms(100);
            lsp_initialize(initial_state);
            napms(500);
        }

        if (target_line > 0) {
            initial_state->cursor.line = target_line - 1;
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

    if (g_headless_mode) {
        int ret = headless_run(initial_state, headless_cmd_count, headless_cmds, dump_mode);
        stop_and_log_work();
        for (int i = 0; i < workspace_manager.num_workspaces; i++) {
            free_workspace(workspace_manager.workspaces[i]);
        }
        free(workspace_manager.workspaces);
        pthread_mutex_destroy(&global_grep_state.mutex);
        return ret;
    }

    run_editor_event_loop();

    stop_and_log_work();
    
    for (int i = 0; i < workspace_manager.num_workspaces; i++) {
        free_workspace(workspace_manager.workspaces[i]);
    }
    free(workspace_manager.workspaces);
        
    plugin_engine_cleanup();
    pthread_mutex_destroy(&global_grep_state.mutex);
    printf("\033_Ga=d,d=a;\033\\"); // Clear all Kitty images
    fflush(stdout);
    endwin(); 
    return 0;
}
