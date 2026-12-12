#include "defs.h"
#include "app_init.h"
#include "event_loop.h"
#include "lifecycle.h"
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


bool g_safe_mode = false;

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
    lifecycle_install_signal_handlers();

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

    AppInitOptions init_options = {
        .program_path = argv[0],
        .target_filename = target_filename,
        .target_line = target_line,
    };
    EditorState *initial_state = app_initialize(&init_options);

    if (g_headless_mode) {
        int ret = headless_run(initial_state, headless_cmd_count, headless_cmds, dump_mode);
        return lifecycle_shutdown(ret, true);
    }

    run_editor_event_loop();

    return lifecycle_shutdown(0, false);
}
