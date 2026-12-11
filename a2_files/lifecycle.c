#include "defs.h"
#include "lifecycle.h"

#include "window_management.h"
#include "plugin_engine.h"
#include "timer.h"

#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool lifecycle_shutdown_started = false;

static void emergency_crash_handler(int sig) {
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

void lifecycle_install_signal_handlers(void) {
    signal(SIGSEGV, emergency_crash_handler);
    signal(SIGILL, emergency_crash_handler);
    signal(SIGABRT, emergency_crash_handler);
    signal(SIGPIPE, SIG_IGN);
}

int lifecycle_shutdown(int exit_code, bool headless_mode) {
    if (lifecycle_shutdown_started) {
        return exit_code;
    }
    lifecycle_shutdown_started = true;

    stop_and_log_work();

    for (int i = 0; i < workspace_manager.num_workspaces; i++) {
        free_workspace(workspace_manager.workspaces[i]);
    }
    free(workspace_manager.workspaces);

    if (!headless_mode) {
        plugin_engine_cleanup();
    }

    pthread_mutex_destroy(&global_grep_state.mutex);

    if (!headless_mode) {
        printf("\033_Ga=d,d=a;\033\\"); // Clear all Kitty images
        fflush(stdout);
        endwin();
    }

    return exit_code;
}
