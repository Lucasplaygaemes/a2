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

static void terminal_forward_key(int pty_fd, wint_t ch) {
    if (pty_fd == -1) return;
    const void *bytes = NULL;
    size_t length = 0;
    char single_byte;
    char mb_buf[MB_CUR_MAX + 1];

    if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
        single_byte = 0x7f;
        bytes = &single_byte;
        length = 1;
    } else if (ch == '\n' || ch == KEY_ENTER || ch == 13) {
        single_byte = '\r';
        bytes = &single_byte;
        length = 1;
    } else if (ch == KEY_UP) {
        bytes = "\033[A";
        length = 3;
    } else if (ch == KEY_DOWN) {
        bytes = "\033[B";
        length = 3;
    } else if (ch == KEY_RIGHT) {
        bytes = "\033[C";
        length = 3;
    } else if (ch == KEY_LEFT) {
        bytes = "\033[D";
        length = 3;
    } else {
        int n = wctomb(mb_buf, ch);
        if (n > 0) {
            bytes = mb_buf;
            length = (size_t)n;
        }
    }

    if (bytes && !a2_write_all(pty_fd, bytes, length)) {
        A2_LOG(LOG_WARN, TAG_UI, "Failed to forward key to terminal: %s", strerror(errno));
    }
}

void run_editor_event_loop(void) {
    redraw_all_windows();
    bool should_exit = false;
    int check_counter = 0;
    time_t last_second = time(NULL);
    while (!should_exit) {
        // Force redraw if second changed (for the clock)
        time_t current_time_now = time(NULL);
        if (current_time_now != last_second) {
            last_second = current_time_now;
            if (workspace_manager.num_workspaces > 0) {
                Workspace *ws = ACTIVE_WS;
                for (int i = 0; i < ws->num_windows; i++) {
                    if (ws->windows[i]->type == WINDOW_TYPE_EDITOR && ws->windows[i]->state) {
                        ws->windows[i]->state->buffer.is_dirty = true;
                    }
                }
            }
        }

        if (workspace_manager.num_workspaces == 0) {
            should_exit = true;
            continue;
        }
        
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(STDIN_FILENO, &readfds);
        int max_fd = STDIN_FILENO;

        // Add terminal and LSP FDs to the select set
        for (int i = 0; i < workspace_manager.num_workspaces; i++) {
            Workspace *ws = workspace_manager.workspaces[i];
            for (int j = 0; j < ws->num_windows; j++) {
                EditorWindow *jw = ws->windows[j];
                if (jw->type == WINDOW_TYPE_TERMINAL && jw->term.pty_fd != -1) {
                    FD_SET(jw->term.pty_fd, &readfds);
                    if (jw->term.pty_fd > max_fd) max_fd = jw->term.pty_fd;
                } else if (jw->type == WINDOW_TYPE_EDITOR && jw->state && jw->state->lsp.client && jw->state->lsp.client->stdout_fd != -1) {
                    FD_SET(jw->state->lsp.client->stdout_fd, &readfds);
                    if (jw->state->lsp.client->stdout_fd > max_fd) max_fd = jw->state->lsp.client->stdout_fd;
                }
            }
            // Monitoring Floating Terminal PTY even if hidden
            if (ws->floating_term && ws->floating_term->term.pty_fd != -1) {
                FD_SET(ws->floating_term->term.pty_fd, &readfds);
                if (ws->floating_term->term.pty_fd > max_fd) max_fd = ws->floating_term->term.pty_fd;
            }
        }

        // Use a timeout to make the loop non-blocking
        struct timeval timeout;
        timeout.tv_sec = 0;
        timeout.tv_usec = 50000; // 50ms

        int activity = select(max_fd + 1, &readfds, NULL, NULL, &timeout);

        if (activity < 0 && errno != EINTR) {
            perror("select error");
            continue;
        }

        // Process keyboard input
        if (FD_ISSET(STDIN_FILENO, &readfds)) {
            Workspace *ws = ACTIVE_WS;
            if (ws->floating_term && ws->floating_terminal_visible && ws->floating_term->term.pty_fd != -1) {
                wint_t ch;
                if (wget_wch(stdscr, &ch) != ERR) {
                    bool shortcut_consumed = false;
                    
                    // 1. Check for Alt shortcuts (ESC + key)
                    if (ch == 27) {
                        nodelay(stdscr, TRUE);
                        wint_t next_ch;
                        int res = wget_wch(stdscr, &next_ch);
                        nodelay(stdscr, FALSE);
                        if (res != ERR) {
                            if (handle_global_shortcut(next_ch, true, false, &should_exit)) {
                                shortcut_consumed = true;
                            }
                        }
                    } 
                    // 2. Check for Ctrl and other modified global shortcuts
                    else if (ch > 0 && ch < 32 && ch != 10 && ch != 13 && ch != 9 && ch != 8) {
                        if (handle_global_shortcut(ch, false, true, &should_exit)) {
                            shortcut_consumed = true;
                        }
                    }
                    // 3. Check for any other direct global shortcut (ONLY for special/function keys)
                    else if (ch >= 256) {
                        if (handle_global_shortcut(ch, false, false, &should_exit)) {
                            shortcut_consumed = true;
                        }
                    }

                    if (!shortcut_consumed) {
                        terminal_forward_key(ws->floating_term->term.pty_fd, ch);
                    }
                }
                continue; // Skip normal input processing
            }

            EditorWindow *active_jw = ws->windows[ws->active_window_idx];
            if (active_jw->type == WINDOW_TYPE_EDITOR) {
                wint_t ch;
                if (wget_wch(stdscr, &ch) != ERR) {
                     process_editor_input(active_jw->state, ch, &should_exit);
                }
            } else if (active_jw->type == WINDOW_TYPE_HELP) {
                wint_t ch;
                if (wget_wch(stdscr, &ch) != ERR) {
                    help_viewer_process_input(active_jw, ch, &should_exit);
                }
            } else if (active_jw->type == WINDOW_TYPE_SETTINGS_PANEL) {
                wint_t ch;
                if (wget_wch(stdscr, &ch) != ERR) {
                    settings_panel_process_input(active_jw, ch, &should_exit);
                }
            } else if (active_jw->type == WINDOW_TYPE_EXPLORER) {
                wint_t ch;
                if (wget_wch(stdscr, &ch) != ERR) {
                    explorer_process_input(active_jw, ch, &should_exit);
                }
            } else if (active_jw->type == WINDOW_TYPE_TERMINAL && active_jw->term.pty_fd != -1) {
                wint_t ch;
                if (wget_wch(stdscr, &ch) != ERR) {
                    bool shortcut_consumed = false;
                    
                    // check for Alt shortcuts (ESC + key)
                    if (ch == 27) {
                        nodelay(stdscr, TRUE);
                        wint_t next_ch;
                        int res = wget_wch(stdscr, &next_ch);
                        nodelay(stdscr, FALSE);
                        if (res != ERR) {
                            if (handle_global_shortcut(next_ch, true, false, &should_exit)) {
                                shortcut_consumed = true;
                            }
                        }
                    } 
                    // check for Ctrl and other global shortcuts (exclude basic keys like Enter/Tab/BS)
                    else if (ch > 0 && ch < 32 && ch != 10 && ch != 13 && ch != 9 && ch != 8) {
                        if (handle_global_shortcut(ch, false, true, &should_exit)) {
                            shortcut_consumed = true;
                        }
                    }
                    // navigation shortcuts
                    else if (ch == KEY_CTRL_RIGHT_BRACKET || ch == KEY_CTRL_LEFT_BRACKET) {
                        if (handle_global_shortcut(ch, false, true, &should_exit)) {
                            shortcut_consumed = true;
                        }
                    }

                    if (!shortcut_consumed) {
                        terminal_forward_key(active_jw->term.pty_fd, ch);
                    }
                } 
            } else if (active_jw->type == WINDOW_TYPE_TERMINAL && active_jw->term.pty_fd == -1) {
                // Handle input for a "dead" terminal (process finished)
                wint_t ch;
                if (wget_wch(stdscr, &ch) != ERR) {
                    if (ch == 27) { // Alt key
                        nodelay(stdscr, TRUE);
                        int next_ch = wgetch(stdscr);
                        nodelay(stdscr, FALSE);
                        if (next_ch != ERR) {
                            handle_global_shortcut(next_ch, true, false, &should_exit);
                        }
                    } else {
                        // Check for Ctrl/Simple shortcuts
                        bool is_ctrl = (ch > 0 && ch < 32 && ch != 10 && ch != 13 && ch != 9);
                        handle_global_shortcut(ch, false, is_ctrl, &should_exit);
                    }
                }
            }
        }

        // If the input processing resulted in an exit command, skip the rest of the loop.
        if (should_exit) continue;

        // Process terminal and LSP output
        for (int i = 0; i < workspace_manager.num_workspaces; i++) {
            Workspace *ws = workspace_manager.workspaces[i];
            for (int j = 0; j < ws->num_windows; j++) {
                EditorWindow *jw = ws->windows[j];
                // Process terminal output
                if (jw->type == WINDOW_TYPE_TERMINAL && jw->term.pty_fd != -1 && FD_ISSET(jw->term.pty_fd, &readfds)) {
                    char buffer[4096];
                    ssize_t bytes_lidos = read(jw->term.pty_fd, buffer, sizeof(buffer) - 1);
                    if (bytes_lidos > 0) {
                        buffer[bytes_lidos] = '\0';
                        vterm_render(jw->term.vterm, buffer, bytes_lidos);
                    } else {
                        // Process finished or error. Mark terminal as "dead" but keep content.
                        close(jw->term.pty_fd);
                        jw->term.pty_fd = -1;
                        waitpid(jw->term.pid, NULL, 0); // Clean up the zombie process
                        jw->term.pid = -1;

                        // Append a message to the vterm buffer itself to indicate completion
                        char* end_msg = "\r\n\n[Processo finalizado. Pressione Alt+X para fechar]";
                        vterm_render(jw->term.vterm, end_msg, strlen(end_msg));
                    }
                }
                // Process LSP output
                else if (jw->type == WINDOW_TYPE_EDITOR && jw->state && jw->state->lsp.client && jw->state->lsp.client->stdout_fd != -1 && FD_ISSET(jw->state->lsp.client->stdout_fd, &readfds)) {
                    char buffer[4096];
                    ssize_t bytes_lidos = read(jw->state->lsp.client->stdout_fd, buffer, sizeof(buffer) - 1);
                    if (bytes_lidos > 0) {
                        buffer[bytes_lidos] = '\0';
                        lsp_process_received_data(jw->state, buffer, bytes_lidos);
                    }
                }
            }
            
            // Process floating terminal output
            if (ws->floating_term && ws->floating_term->term.pty_fd != -1 && FD_ISSET(ws->floating_term->term.pty_fd, &readfds)) {
                char buffer[4096];
                ssize_t bytes_lidos = read(ws->floating_term->term.pty_fd, buffer, sizeof(buffer) - 1);
                if (bytes_lidos > 0) {
                    buffer[bytes_lidos] = '\0';
                    vterm_render(ws->floating_term->term.vterm, buffer, bytes_lidos);
                } else {
                    // Process finished or error. 
                    close(ws->floating_term->term.pty_fd);
                    ws->floating_term->term.pty_fd = -1;
                    waitpid(ws->floating_term->term.pid, NULL, 0); 
                    ws->floating_term->term.pid = -1;
                    ws->floating_terminal_visible = false; 
                    redraw_all_windows();
                }
            }
        }
        
        // Periodically check for dead processes
        if (check_counter++ % 10 == 0) {
             int status;
             while (waitpid(-1, &status, WNOHANG) > 0);

             // Check for external file modifications in the active window
             if (workspace_manager.num_workspaces > 0 && ACTIVE_WS->num_windows > 0) {
                 EditorWindow *active_jw = ACTIVE_WS->windows[ACTIVE_WS->active_window_idx];
                 if (active_jw && active_jw->type == WINDOW_TYPE_EDITOR && active_jw->state) {
                    check_external_modification(active_jw->state);
                    editor_update_git_gutter(active_jw->state);
                    lsp_watchdog_check(active_jw->state);
                 }
             }
        }

        // Periodic auto-save
        time_t current_time = time(NULL);
        for (int i = 0; i < workspace_manager.num_workspaces; i++) {
            Workspace *ws = workspace_manager.workspaces[i];
            for (int j = 0; j < ws->num_windows; j++) {
                EditorWindow *jw = ws->windows[j];
                if (jw->type == WINDOW_TYPE_EDITOR && jw->state && jw->state->buffer.modified) {
                    if (current_time - jw->state->buffer.last_auto_save_time >= AUTO_SAVE_INTERVAL) {
                        auto_save(jw->state);
                        jw->state->buffer.last_auto_save_time = current_time;
                    }
                }
            }
        }
        
        // Debouncers for LSP completion, spell hover, and image preview
        process_active_editor_debouncers();
                            
        pthread_mutex_lock(&global_grep_state.mutex);
        if (global_grep_state.results_ready) {
            global_grep_state.results_ready = false;
            pthread_mutex_unlock(&global_grep_state.mutex);
            display_grep_results();
        } else {
            pthread_mutex_unlock(&global_grep_state.mutex);
        }
        plugin_engine_trigger_event(NULL, A2_EVENT_IDLE, NULL);
        redraw_all_windows();
    }
}
