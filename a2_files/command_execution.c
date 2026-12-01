#include "command_execution.h" // Include its own header
#include "project.h"
#include "defs.h" // For EditorState, etc.
#include "fileio.h" // For save_file, load_file, get_syntax_file_from_extension, load_syntax_file
#include "lsp_client.h" // For lsp_did_save, lsp_did_change
#include "screen_ui.h" // For display_help_screen, display_output_screen
#include "window_management.h" // For closing the active window
#include "others.h" // For trim_whitespace, display_work_summary, and editor_set_status_msg
#include "timer.h" // For display_work_summary
#include "cache.h"
#include "themes.h"
#include "diff.h"
#include "settings.h"
#include "logger.h"
#include "local_history.h"
#include "plugin_engine.h"
#include "process_exec.h"
#include "io_utils.h"

#include <sys/stat.h>
#include <ctype.h> // For isspace
#include <errno.h> // For errno
#include <unistd.h> // For chdir, getcwd, close
#include <sys/wait.h> // For WIFEXITED, WEXITSTATUS
#include <stdint.h>

void load_global_config();

static bool append_quoted_terminal_arg(char *buffer, size_t buffer_size,
                                       size_t *offset, const char *arg) {
    size_t needed = 2;
    for (const char *p = arg; *p; p++) {
        needed += (*p == '"' || *p == '\\') ? 2 : 1;
    }
    if (*offset > buffer_size || needed >= buffer_size - *offset) return false;

    buffer[(*offset)++] = '"';
    for (const char *p = arg; *p; p++) {
        if (*p == '"' || *p == '\\') buffer[(*offset)++] = '\\';
        buffer[(*offset)++] = *p;
    }
    buffer[(*offset)++] = '"';
    buffer[*offset] = '\0';
    return true;
}

static void process_gdb_command(EditorState *state, const char *args, bool tui_mode) {
    char gdb_cmd[1024];
    const char *flag = tui_mode ? "-tui" : "-q";
    if (args && strlen(args) > 0) {
        snprintf(gdb_cmd, sizeof(gdb_cmd), "gdb %s %s", flag, args);
    } else {
        const char *fn = state->buffer.filename;
        if (fn && strlen(fn) > 0) {
            char target[512];
            strncpy(target, fn, sizeof(target) - 1);
            target[sizeof(target) - 1] = '\0';
            
            char *dot = strrchr(target, '.');
            if (dot && (strcmp(dot, ".c") == 0 || strcmp(dot, ".cpp") == 0)) {
                *dot = '\0';
            }
            
            if (access(target, X_OK) == 0) {
                snprintf(gdb_cmd, sizeof(gdb_cmd), "gdb %s ", flag);
                size_t offset = strlen(gdb_cmd);
                if (!append_quoted_terminal_arg(gdb_cmd, sizeof(gdb_cmd), &offset, target)) {
                    editor_set_status_msg(state, "GDB target path is too long.");
                    return;
                }
            } else if (access("./a.out", X_OK) == 0) {
                snprintf(gdb_cmd, sizeof(gdb_cmd), "gdb %s ./a.out", flag);
            } else {
                editor_set_status_msg(state, "Compiling %s for debugging...", fn);
                int res = run_cmd("gcc", "-g", fn, "-o", target, NULL);
                if (res == 0 && access(target, X_OK) == 0) {
                    snprintf(gdb_cmd, sizeof(gdb_cmd), "gdb %s ", flag);
                    size_t offset = strlen(gdb_cmd);
                    if (!append_quoted_terminal_arg(gdb_cmd, sizeof(gdb_cmd), &offset, target)) {
                        editor_set_status_msg(state, "GDB target path is too long.");
                        return;
                    }
                } else {
                    snprintf(gdb_cmd, sizeof(gdb_cmd), "gdb %s", flag);
                }
            }
        } else {
            snprintf(gdb_cmd, sizeof(gdb_cmd), "gdb %s", flag);
        }
    }
    
    execute_command_in_split(gdb_cmd);
    editor_set_status_msg(state, "GDB started (%s)", gdb_cmd);
}

static void resolve_filename_for_save(const char *input_path, char *out_abs_path, size_t max_len) {
    if (!input_path || input_path[0] == '\0') {
        out_abs_path[0] = '\0';
        return;
    }
    while (isspace((unsigned char)*input_path)) input_path++;
    if (*input_path == '\0') {
        out_abs_path[0] = '\0';
        return;
    }

    char abs_path[PATH_MAX];
    if (realpath(input_path, abs_path) != NULL) {
        a2_strlcpy(out_abs_path, abs_path, max_len);
        return;
    }

    if (input_path[0] == '/') {
        a2_strlcpy(out_abs_path, input_path, max_len);
    } else {
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof(cwd)) != NULL) {
            int r = snprintf(out_abs_path, max_len, "%s/%s", cwd, input_path);
            if (r >= (int)max_len) { out_abs_path[max_len - 1] = '\0'; }
        } else {
            a2_strlcpy(out_abs_path, input_path, max_len);
        }
    }
}

void process_command(EditorState *state, bool *should_exit) {
    A2_LOG(LOG_INFO, TAG_CORE, "Command: %s", state->input.command_buffer);
    
    // Tratamento de Busca (/) integrada na barra de comando
    if (state->input.command_buffer[0] == '/') {
        editor_perform_search(state, state->input.command_buffer + 1);
        state->input.mode = NORMAL;
        return;
    }

    if (state->input.command_buffer[0] == '!') {
        if (g_safe_mode) {
            editor_set_status_msg(state, "Terminal/External features disabled in Safe Mode. Run :full_load");
            state->input.mode = NORMAL;
            return;
        }
        execute_shell_command(state);
        add_to_command_history(state, state->input.command_buffer);
        state->input.mode = NORMAL;
        return;
    }
    add_to_command_history(state, state->input.command_buffer);
    char command[100], args[1024] = "";
    char *buffer_ptr = state->input.command_buffer;
    int i = 0;
    while(i < 99 && *buffer_ptr && !isspace(*buffer_ptr)) command[i++] = *buffer_ptr++;
    command[i] = '\0';
    if(isspace(*buffer_ptr)) buffer_ptr++;
    char *trimmed_args = trim_whitespace(buffer_ptr);
    strncpy(args, trimmed_args, sizeof(args) - 1);
    args[sizeof(args)-1] = '\0';

    if (g_safe_mode) {
        if (strcmp(command, "term") == 0 || strcmp(command, "termside") == 0 ||
            strcmp(command, "gstatus") == 0 || strcmp(command, "gadd") == 0 ||
            strcmp(command, "gcommit") == 0 || strcmp(command, "gpush") == 0 ||
            strcmp(command, "gpull") == 0 || strcmp(command, "gcc") == 0) {
            editor_set_status_msg(state, "Terminal features disabled in Safe Mode. Run :full_load");
            state->input.mode = NORMAL;
            return;
        }
    }

    if (strcmp(command, "q") == 0) {
        close_active_window(should_exit);
        return; 
    } else if (strcmp(command, "q!") == 0) {
        state->buffer.modified = false;
        close_active_window(should_exit);
        return;
    } else if (strcmp(command, "wq") == 0) {
        // If buffer has no name, prompt for one before saving
        if (strcmp(state->buffer.filename, "[No Name]") == 0 || state->buffer.filename[0] == '\0') {
            char new_name[PATH_MAX] = "";
            if (!ui_ask_input("Save as:", new_name, sizeof(new_name)) || new_name[0] == '\0') {
                editor_set_status_msg(state, "Save cancelled.");
                return;
            }
            char abs_path[PATH_MAX];
            resolve_filename_for_save(new_name, abs_path, sizeof(abs_path));
            if (abs_path[0] != '\0') {
                a2_strlcpy(state->buffer.filename, abs_path, sizeof(state->buffer.filename));
                const char *syntax_file = get_syntax_file_from_extension(state->buffer.filename);
                load_syntax_file(state, syntax_file);
            }
        }
        save_file(state);
        if (!state->buffer.modified) { // Only close if save was successful
            close_active_window(should_exit);
        }
        return;
    } else if (strcmp(command, "w") == 0 || strcmp(command, "w!") == 0) {
        bool forced = (strcmp(command, "w!") == 0);
        if (state->buffer.is_readonly && !forced) {
            editor_set_status_msg(state, "Buffer is read-only. Use :w! to force write or :set noreadonly.");
            return;
        }
        if (strlen(args) > 0) {
            char abs_path[PATH_MAX];
            resolve_filename_for_save(args, abs_path, sizeof(abs_path));
            if (abs_path[0] != '\0') {
                a2_strlcpy(state->buffer.filename, abs_path, sizeof(state->buffer.filename));
                const char *syntax_file = get_syntax_file_from_extension(state->buffer.filename);
                load_syntax_file(state, syntax_file);
            }
        } else if (strcmp(state->buffer.filename, "[No Name]") == 0 || state->buffer.filename[0] == '\0') {
            // No args and no filename: prompt the user
            char new_name[PATH_MAX] = "";
            if (!ui_ask_input("Save as:", new_name, sizeof(new_name)) || new_name[0] == '\0') {
                editor_set_status_msg(state, "Save cancelled.");
                return;
            }
            char abs_path[PATH_MAX];
            resolve_filename_for_save(new_name, abs_path, sizeof(abs_path));
            if (abs_path[0] != '\0') {
                a2_strlcpy(state->buffer.filename, abs_path, sizeof(state->buffer.filename));
                const char *syntax_file = get_syntax_file_from_extension(state->buffer.filename);
                load_syntax_file(state, syntax_file);
            }
        }
        save_file(state);
        if (state->lsp.enabled) {
            lsp_did_save(state);
        }
    } else if (strcmp(command, "help") == 0) {
        display_help_viewer("a2_help.txt");
    } else if (strcmp(command, "guia") == 0 || strcmp(command, "guide") == 0) {
        display_help_viewer("guia.txt");
    } else if (strcmp(command, "about") == 0) {
        display_help_viewer("about.txt");
    } else if (strcmp(command, "ksc") == 0) {
        display_dynamic_ksc();
    } else if (strcmp(command, "gstatus") == 0) {
        char *const cmd[] = {"git", "status", NULL};
        create_generic_terminal_window(cmd);
    } else if (strcmp(command, "gadd") == 0) {
        if (strlen(args) > 0) {
            char *const cmd[] = {"git", "add", args, NULL};
            create_generic_terminal_window(cmd);
        } else {
            editor_set_status_msg(state, "Usage: :gadd <file_path or .>");
        }
    } else if (strcmp(command, "gcommit") == 0) {
        if (strlen(args) > 0) {
            char *const cmd[] = {"git", "commit", "-m", args, NULL};
            create_generic_terminal_window(cmd);
        } else {
            char *const cmd[] = {"git", "commit", NULL};
            create_generic_terminal_window(cmd);
        }
    } else if (strcmp(command, "gpush") == 0) {
        char *const cmd[] = {"git", "push", NULL};
        create_generic_terminal_window(cmd);
    } else if (strcmp(command, "gpull") == 0) {
        char *const cmd[] = {"git", "pull", NULL};
        create_generic_terminal_window(cmd);
    } else if (strcmp(command, "theme") == 0) {
        if (strlen(args) > 0) {
            char theme_name[1024 + 16];
            if (strstr(args, ".theme")) {
                snprintf(theme_name, sizeof(theme_name), "%s", args);
            } else {
                snprintf(theme_name, sizeof(theme_name), "%s.theme", args);
            }
            
            if (load_theme(theme_name)) {
                apply_theme();
                redraw_all_windows();
                save_default_theme(theme_name);
                editor_set_status_msg(state, "Theme set to %.100s", args);
            } else {
                editor_set_status_msg(state, "Error: Theme '%s' not found.", args);
            }
        } else {
            editor_set_status_msg(state, "Usage: :theme <themename>");
        }
    } else if (strcmp(command, "gcc") == 0) {
        if (strcmp(state->buffer.filename, "[No Name]") == 0) {
            editor_set_status_msg(state, "Save the file before compile.");
        } else {
            make_make_file(state, args);
            }
    } else if (strcmp(command, "lsp-start") == 0) {
        if (g_safe_mode) {
            editor_set_status_msg(state, "Attempting to start LSP (Bypassing safe mode restriction)...");
            g_safe_mode = false;
            lsp_initialize(state);
            g_safe_mode = true;
        } else {
            editor_set_status_msg(state, "LSP is already enabled. Use :lsp-restart to restart it.");
        }
    } else if (strcmp(command, "load-config") == 0) {
        if (g_safe_mode) {
            load_global_config();
            load_keybindings();
            editor_set_status_msg(state, "Configurations and keybindings loaded.");
        } else {
            editor_set_status_msg(state, "Configurations are already loaded.");
        }
    } else if (strcmp(command, "full_load") == 0) {
        if (g_safe_mode) {
            A2_LOG(LOG_INFO, TAG_CORE, "Starting FULL LOAD from safe mode...");
            editor_set_status_msg(state, "Running full load... check logs.");
            
            A2_LOG(LOG_INFO, TAG_CORE, "Loading configurations...");
            load_global_config();
            
            A2_LOG(LOG_INFO, TAG_CORE, "Loading custom tasks...");
            load_custom_tasks();
            
            A2_LOG(LOG_INFO, TAG_CORE, "Loading keybindings...");
            load_keybindings();
            
            A2_LOG(LOG_INFO, TAG_CORE, "Loading macros...");
            load_macros(state);
            
            A2_LOG(LOG_INFO, TAG_CORE, "Loading themes...");
            char *default_theme_name = load_default_theme_name();
            bool theme_loaded = false;
            if (default_theme_name) {
                theme_loaded = load_theme(default_theme_name);
                free(default_theme_name);
            }
            if (!theme_loaded) {
                load_theme("dark.theme");
            }
            apply_theme();
            
            A2_LOG(LOG_INFO, TAG_CORE, "Initializing LSP...");
            lsp_initialize(state);
            
            g_safe_mode = false; // Turn off safe mode!
            editor_set_status_msg(state, "Full load complete! Safe mode disabled.");
            A2_LOG(LOG_INFO, TAG_CORE, "FULL LOAD completed successfully.");
            redraw_all_windows();
        } else {
            editor_set_status_msg(state, "Not in safe mode. Full load not needed.");
        }
    } else if (strcmp(command, "rc") == 0) {
        editor_reload_file(state);
    } else if (strcmp(command, "task") == 0 || strcmp(command, "tasks") == 0) {
        void ui_create_task();
        ui_create_task();
        editor_set_status_msg(state, "Task updated. Check the Shortcuts menu.");
    } else if (strcmp(command, "rc!") == 0) {
        if (strcmp(state->buffer.filename, "[No Name]") == 0) {
            editor_set_status_msg(state, "No file name to reload.");
        } else {
            load_file(state, state->buffer.filename);
            editor_set_status_msg(state, "File reloaded (force).");
        }
    } else if (strcmp(command, "open") == 0) {
        if (strlen(args) > 0) {
            load_file(state, args);
            lsp_initialize(state); // Initialize LSP for the new file
        } else {
            editor_set_status_msg(state, "Usage: :open <filename>");
        }
    } else if (strcmp(command, "new") == 0) {
        for (int i = 0; i < state->buffer.num_lines; i++) { if(state->buffer.lines[i]) {
        free(state->buffer.lines[i]); state->buffer.lines[i] = NULL; } }
        state->buffer.num_lines = 1; state->buffer.lines[0] = calloc(1, 1); strcpy(state->buffer.filename, "[No Name]");
        state->cursor.line = 0; state->cursor.col = 0; state->cursor.ideal_col = 0; state->view.top_line = 0; state->view.left_col = 0;
        state->buffer.modified = false;
        if (state->buffer.shadow_copy) { free(state->buffer.shadow_copy); state->buffer.shadow_copy = NULL; }
        editor_set_status_msg(state, "New file opened.");
    } else if (strcmp(command, "timer") == 0) {
        display_work_summary();
    } else if (strcmp(command, "settings") == 0) {
        if (g_headless_mode || strlen(args) > 0) {
            handle_settings_command(state, args);
        } else {
            create_settings_panel_window();
        }
    } else if (strcmp(command, "diff") == 0) {
        if (strlen(args) > 0) {
            diff_command(state, args);
        } else {
            start_interactive_diff(state);
        }
    } else if (strcmp(command, "set") == 0) {
        char set_cmd[100] = "", set_val[100] = "";
        int items = sscanf(args, "%99s %99s", set_cmd, set_val);

        if (items >= 1) {
            if (strcmp(set_cmd, "paste") == 0) {
                state->input.paste_mode = true;
                state->input.auto_indent = false;
                editor_set_status_msg(state, "-- PASTE MODE ON --");
            } else if (strcmp(set_cmd, "nopaste") == 0) {
                state->input.paste_mode = false;
                state->input.auto_indent = true;
                editor_set_status_msg(state, "-- PASTE MODE OFF --");
            } else if (strcmp(set_cmd, "wrap") == 0) {
                state->view.word_wrap = true;
                editor_set_status_msg(state, "Word wrap enabled");
            } else if (strcmp(set_cmd, "nowrap") == 0) {
                state->view.word_wrap = false;
                editor_set_status_msg(state, "Word wrap disabled");
            } else if (strcmp(set_cmd, "gutter") == 0) {
                global_config.git_gutter_enabled = true;
                editor_update_git_gutter(state);
                editor_set_status_msg(state, "Git gutter enabled");
            } else if (strcmp(set_cmd, "nogutter") == 0) {
                global_config.git_gutter_enabled = false;
                editor_update_git_gutter(state);
                editor_set_status_msg(state, "Git gutter disabled");
            } else if (strcmp(set_cmd, "spelllang") == 0 && items == 2) {
                if (spell_checker_load_dict(&state->spell.checker, set_val)) {
                    editor_set_status_msg(state, "Spell checker language set to: %s", set_val);
                    mark_all_lines_dirty(state); // Force redraw to apply highlighting
                } else {
                    editor_set_status_msg(state, "Error: Could not load dictionary for '%s'", set_val);
                }
            } else if (strcmp(set_cmd, "nospell") == 0) {
                spell_checker_unload_dict(&state->spell.checker);
                editor_set_status_msg(state, "Spell checker disabled.");
                mark_all_lines_dirty(state); // Force redraw to remove highlighting
            } else if (strcmp(set_cmd, "bar") == 0 && items == 2) {
                int mode = atoi(set_val);
                if (mode == 0 || mode == 1) {
                    Workspace *ws = ACTIVE_WS;
                    for (int i = 0; i < ws->num_windows; i++) {
                        if (ws->windows[i]->type == WINDOW_TYPE_EDITOR && ws->windows[i]->state) {
                            ws->windows[i]->state->view.status_bar_mode = mode;
                        }
                    }
                    editor_set_status_msg(state, "Status bar set to style %d", mode);
                } else {
                    editor_set_status_msg(state, "Invalid bar style. Use 0 or 1.");
                }
            } else if (strcmp(set_cmd, "readonly") == 0 || strcmp(set_cmd, "ro") == 0) {
                state->buffer.is_readonly = true;
                editor_set_status_msg(state, "Buffer is now Read-Only.");
            } else if (strcmp(set_cmd, "noreadonly") == 0 || strcmp(set_cmd, "noro") == 0) {
                state->buffer.is_readonly = false;
                editor_set_status_msg(state, "Buffer is now Editable.");
            } else if (strcmp(set_cmd, "readonly!") == 0 || strcmp(set_cmd, "ro!") == 0) {
                state->buffer.is_readonly = !state->buffer.is_readonly;
                editor_set_status_msg(state, state->buffer.is_readonly ? "Buffer is now Read-Only." : "Buffer is now Editable.");
            } else if (strcmp(set_cmd, "themedir") == 0 && items == 2) {
                char abs_path[PATH_MAX];
                if (realpath(set_val, abs_path) == NULL) {
                    // If realpath fails (dir might not exist yet), use as is but warn
                    strncpy(abs_path, set_val, PATH_MAX - 1);
                }
                
                char config_path[PATH_MAX];
                get_theme_config_path(config_path, sizeof(config_path));
                FILE* f = fopen(config_path, "w");
                if (f) {
                    fprintf(f, "%s", abs_path);
                    fclose(f);
                    editor_set_status_msg(state, "Theme directory set to: %s", abs_path);
                } else {
                    editor_set_status_msg(state, "Error setting theme directory.");
                }
            } else {
                editor_set_status_msg(state, "Unknown argument for set: %s", args);
            }
        } else {
            editor_set_status_msg(state, "Usage: :set <option> [value]");
        }
    } else if (strcmp(command, "savemacros") == 0) {
                save_macros(state);
            } else if (strcmp(command, "loadmacros") == 0) {
                load_macros(state);
                editor_set_status_msg(state, "Macros loaded.");
            } else if (strcmp(command, "listmacros") == 0 || strcmp(command, "macros") == 0) {
                display_macros_list(state);
            } else if (strcmp(command, "marks") == 0) {
                char marks_buf[1024] = "Active marks:\n";
                bool any = false;
                for (int i = 0; i < 26; i++) {
                    if (state->buffer.marks[i].active) {
                        char entry[64];
                        snprintf(entry, sizeof(entry), "  '%c'  line %-5d  col %d\n",
                                 'a' + i,
                                 state->buffer.marks[i].line + 1,
                                 state->buffer.marks[i].col);
                        strncat(marks_buf, entry, sizeof(marks_buf) - strlen(marks_buf) - 1);
                        any = true;
                    }
                }
                if (!any)
                    strncpy(marks_buf, "No marks set.", sizeof(marks_buf) - 1);
                editor_set_status_msg(state, "%s", marks_buf);
            } else if (strcmp(command, "grep") == 0) {
                display_content_search(state, args);
            } else if (strcmp(command, "showgrep") == 0) {
                pthread_mutex_lock(&global_grep_state.mutex);
                if (global_grep_state.num_results > 0) {
                    pthread_mutex_unlock(&global_grep_state.mutex);
                    display_grep_results();
                } else {
                    pthread_mutex_unlock(&global_grep_state.mutex);
                    editor_set_status_msg(state, "Nenhum resultado de grep para mostrar.");
                }
            } else if (strcmp(command, "ff") == 0) {
                display_fuzzy_finder(state);
            } else if (strcmp(command, "explorer") == 0) {
                    create_explorer_window();
            } else if (strcmp(command, "llvm") == 0) {
        compile_and_view_llvm(state);
    } else if (strcmp(command, "save-project") == 0) {
                project_save_session(args);
            } else if (strcmp(command, "load-project") == 0) {
                if (strlen(args) > 0) {
                    if (project_load_session(args)) {
                        return;
                    } else {
                        editor_set_status_msg(state, "Could not load project session '%s'.", args);
                    }
                } else {
                    editor_set_status_msg(state, "Usage: :load-project <name>");
                }
            } else if (strcmp(command, "list-projects") == 0) {
                display_project_list();
            } else if (strcmp(command, "logs") == 0) {
                char *log_path = get_cache_filename("a2.log");
                if (log_path) {
                    if (access(log_path, F_OK) == 0) {
                        display_output_screen("--- A2 Logs ---", log_path);
                    } else {
                        editor_set_status_msg(state, "Log file not found at: %s", log_path);
                    }
                    free(log_path);
                }
            } else if (strcmp(command, "term") == 0) {
                execute_command_in_new_workspace(args);
            } else if (strcmp(command, "termside") == 0) {
                execute_command_in_split(args);
            } else if (strcmp(command, "gdb") == 0) {
                process_gdb_command(state, args, false);
            } else if (strcmp(command, "gdb-tui") == 0) {
                process_gdb_command(state, args, true);
            } else if (strcmp(command, "gdb-break") == 0 || strcmp(command, "gdb-b") == 0) {
                if (strlen(args) > 0) {
                    char bk[1024 + 16];
                    snprintf(bk, sizeof(bk), "break %s", args);
                    if (send_cmd_to_terminal_window(bk)) editor_set_status_msg(state, "GDB: %s", bk);
                    else editor_set_status_msg(state, "No active GDB terminal split found.");
                } else {
                    execute_action(ACT_GDB_BREAK, state, NULL);
                }
            } else if (strcmp(command, "gdb-run") == 0 || strcmp(command, "gdb-r") == 0) {
                char run_cmd[1024 + 16] = "run";
                if (strlen(args) > 0) snprintf(run_cmd, sizeof(run_cmd), "run %s", args);
                if (send_cmd_to_terminal_window(run_cmd)) editor_set_status_msg(state, "GDB: %s", run_cmd);
                else editor_set_status_msg(state, "No active GDB terminal split found.");
            } else if (strcmp(command, "gdb-next") == 0 || strcmp(command, "gdb-n") == 0) {
                execute_action(ACT_GDB_NEXT, state, NULL);
            } else if (strcmp(command, "gdb-step") == 0 || strcmp(command, "gdb-s") == 0) {
                execute_action(ACT_GDB_STEP, state, NULL);
            } else if (strcmp(command, "gdb-continue") == 0 || strcmp(command, "gdb-c") == 0) {
                execute_action(ACT_GDB_CONTINUE, state, NULL);
            } else if (strcmp(command, "gdb-print") == 0 || strcmp(command, "gdb-p") == 0) {
                char p_cmd[1024 + 16];
                if (strlen(args) > 0) {
                    snprintf(p_cmd, sizeof(p_cmd), "print %s", args);
                } else {
                    char word[100] = {0};
                    get_word_at_cursor(state, word, sizeof(word));
                    if (word[0]) snprintf(p_cmd, sizeof(p_cmd), "print %s", word);
                    else snprintf(p_cmd, sizeof(p_cmd), "print");
                }
                if (send_cmd_to_terminal_window(p_cmd)) editor_set_status_msg(state, "GDB: %s", p_cmd);
                else editor_set_status_msg(state, "No active GDB terminal split found.");
            } else if (strcmp(command, "gdb-watch") == 0 || strcmp(command, "gdb-w") == 0) {
                char w_cmd[1024 + 16];
                if (strlen(args) > 0) {
                    snprintf(w_cmd, sizeof(w_cmd), "watch %s", args);
                } else {
                    char word[100] = {0};
                    get_word_at_cursor(state, word, sizeof(word));
                    if (word[0]) snprintf(w_cmd, sizeof(w_cmd), "watch %s", word);
                    else snprintf(w_cmd, sizeof(w_cmd), "watch");
                }
                if (send_cmd_to_terminal_window(w_cmd)) editor_set_status_msg(state, "GDB: %s", w_cmd);
                else editor_set_status_msg(state, "No active GDB terminal split found.");
            } else if (strcmp(command, "gdb-backtrace") == 0 || strcmp(command, "gdb-bt") == 0) {
                if (send_cmd_to_terminal_window("backtrace")) editor_set_status_msg(state, "GDB: sent 'backtrace'");
                else editor_set_status_msg(state, "No active GDB terminal split found.");
            } else if (strcmp(command, "gdb-reload") == 0) {
                if (state->buffer.filename[0]) {
                    char target[512];
                    strncpy(target, state->buffer.filename, sizeof(target) - 1);
                    target[sizeof(target) - 1] = '\0';
                    char *dot = strrchr(target, '.');
                    if (dot && (strcmp(dot, ".c") == 0 || strcmp(dot, ".cpp") == 0)) *dot = '\0';
                    int r = run_cmd("gcc", "-g", state->buffer.filename, "-o", target, NULL);
                    if (r == 0) {
                        char reload_cmd[520];
                        snprintf(reload_cmd, sizeof(reload_cmd), "file %s", target);
                        send_cmd_to_terminal_window(reload_cmd);
                        send_cmd_to_terminal_window("run");
                        editor_set_status_msg(state, "GDB: recompiled & reloaded %s", target);
                    } else {
                        editor_set_status_msg(state, "GDB: compilation failed!");
                    }
                }
            } else if (strcmp(command, "gdb-eval") == 0 || strcmp(command, "gdb-exec") == 0) {
                if (strlen(args) > 0) {
                    if (send_cmd_to_terminal_window(args)) editor_set_status_msg(state, "GDB: %s", args);
                    else editor_set_status_msg(state, "No active GDB terminal split found.");
                }
            }

      // LSP Commands
    else if (strncmp(command, "lsp-restart", 11) == 0) {
          process_lsp_restart(state);
      
    } else if (strncmp(command, "lsp-diag", 8) == 0) {
          process_lsp_diagnostics(state);
    
    } else if (strncmp(command, "lsp-definition", 14) == 0) {
          process_lsp_definition(state);
    
    } else if (strncmp(command, "lsp-references", 14) == 0) {
          process_lsp_references(state);
      
    } else if (strncmp(command, "lsp-rename", 10) == 0) {
          // Extract the new name from the command (format: lsp-rename new_name)
          char *space = strchr(command, ' ');
          if (space) {
              process_lsp_rename(state, space + 1);
          } else {
              editor_set_status_msg(state, "Usage: lsp-rename <new_name>");
          }
    } else if (strcmp(command, "lsp-status") == 0) {
          process_lsp_status(state);
          
    } else if (strcmp(command, "lsp-hover") == 0) {
          process_lsp_hover(state);

    } else if (strcmp(command, "lsp-code-action") == 0) {
          lsp_request_code_actions(state);
          
    } else if (strcmp(command, "lsp-symbols") == 0) {
          process_lsp_symbols(state);
    } else if (strcmp(command, "lsp-refresh") == 0) {
        if (state->lsp.enabled) {
            lsp_did_change(state);
            editor_set_status_msg(state, "Diagnostics updated");
        } else {
            editor_set_status_msg(state, "LSP not active");
        }
    } else if (strcmp(command, "lsp-check") == 0) {
        if (state->lsp.enabled) {
            // Force a change to trigger diagnostics
            lsp_did_change(state);
            editor_set_status_msg(state, "LSP check forced");
        } else {
            editor_set_status_msg(state, "LSP not active");
        }
    } else if (strcmp(command, "lsp-debug") == 0) {
        if (state->lsp.enabled) {
              // Force sending didChange to trigger diagnostics
              lsp_did_change(state);
              editor_set_status_msg(state, "LSP Debug: didChange sent");
          }
         else {
              editor_set_status_msg(state, "LSP not active");
          }
    } else if (strcmp(command, "lsp-list") == 0) {
        display_diagnostics_list(state); 
    } else if (strncmp(command, "repeat", 6) == 0 || strncmp(command, "rep", 3) == 0) {
        char *space = strchr(command, ' ');
        if (!space && strlen(args) > 0) space = args - 1;
        int count = 0;
        char text[512] = {0};
        if (space && sscanf(space + 1, "%d %[^\n]", &count, text) == 2 && count > 0) {
            push_undo(state);
            clear_redo_stack(state);
            for (int r = 0; r < count; r++) {
                for (int i = 0; text[i] != '\0'; i++) {
                    if (text[i] == '\\' && text[i+1] == 'n') {
                        editor_handle_enter(state);
                        i++;
                    } else {
                        editor_insert_char(state, (wint_t)(unsigned char)text[i]);
                    }
                }
            }
            editor_set_status_msg(state, "Repeated %d times", count);
        } else {
            editor_set_status_msg(state, "Usage: :repeat <count> <text>");
        }
    } else if (strcmp(command, "history") == 0 || strcmp(command, "local-history") == 0 || strcmp(command, "his") == 0) {
        display_local_history(state);
    } else if (strcmp(command, "history-restore") == 0 || strcmp(command, "his-restore") == 0) {
        int idx = atoi(args);
        restore_local_history_entry(state, idx);
    } else if (strcmp(command, "history-diff") == 0 || strcmp(command, "his-diff") == 0) {
        int idx = atoi(args);
        diff_local_history_entry(state, idx);
    } else if (strcmp(command, "shortcuts-reset") == 0) {
        load_ds_keybindings();
    } else if (strcmp(command, "shortcuts-save") == 0) {
        save_keybindings();
        editor_set_status_msg(state, "Shortcuts saved to sc.a2");
    } else if (strcmp(command, "shortcuts-generate-default") == 0) {
        save_ds_keybindings();
    } else if (strcmp(command, "toggle_auto_indent") == 0) {
        state->input.auto_indent = !state->input.auto_indent;
        editor_set_status_msg(state, "Auto-indent on newline: %s", state->input.auto_indent ? "ON" : "OFF");
    } else if (strcmp(command, "mtw") == 0) {
        if (strlen(args) > 0) {
            int target_ws = atoi(args);
            move_window_to_workspace(target_ws - 1); // Subtract 1 for 0-based index
        } else {
            editor_set_status_msg(state, "Usage: :mtw <workspace_number>");
        }
    } else if (strcmp(command, "..") == 0) {
        if (strlen(state->buffer.previous_filename) > 0 && strcmp(state->buffer.previous_filename, "[No Name]") != 0) {
            char current_file_before_jump[256];
            strcpy(current_file_before_jump, state->buffer.filename);

            load_file(state, state->buffer.previous_filename);

            // Update previous_filename to allow toggling back
            strcpy(state->buffer.previous_filename, current_file_before_jump);
        } else {
            editor_set_status_msg(state, "No previous file to switch to.");
        }
    } else if (command[0] == 's' && command[1] == '/') {
        char *find = strtok(state->input.command_buffer + 2, "/");
        char *replace = strtok(NULL, "/");
        char *flags = strtok(NULL, "/");
        
        if (find) { // `replace` can be empty
            bool is_regex = (flags && strchr(flags, 'r'));
            if (is_regex) {
                editor_do_regex_replace(state, find, replace ? replace : "", flags);
            } else {
                editor_do_replace(state, find, replace ? replace : "", flags);
            }
        } else {
            editor_set_status_msg(state, "Usage: :s/find/replace/[flags]");
        }
    } else if (strcmp(command, "plugins") == 0 || strcmp(command, "plugin-list") == 0) {
        plugin_engine_list_plugins(state);
    } else {
        if (!plugin_engine_dispatch_command(state, command, args)) {
            editor_set_status_msg(state, "Unknown command: %s", command);
        }
    }
    state->input.mode = NORMAL;
}

void execute_shell_command(EditorState *state) {
    char *cmd = state->input.command_buffer + 1;
    if (strncmp(cmd, "cd ", 3) == 0) {
        char *path = cmd + 3;
        if (chdir(path) != 0) {
            editor_set_status_msg(state, "Error changing directory: %s", strerror(errno));
        } else {
            char cwd[1024];
            if (getcwd(cwd, sizeof(cwd)) != 0) {
                char display_cwd[80];
                a2_strlcpy(display_cwd, cwd, sizeof(display_cwd));
                editor_set_status_msg(state, "Current directory: %s", display_cwd);
            }
        }
        return;
    }

    char* temp_output_file = get_cache_filename("editor_shell_output.XXXXXX");
    if (!temp_output_file) {
        editor_set_status_msg(state, "Error creating temporary file path.");
        return;
    }

    int fd = mkstemp(temp_output_file);
    if(fd == -1) { 
        editor_set_status_msg(state, "Error creating temporary file.");
        free(temp_output_file);
        return; 
    }
    close(fd);

    run_shell_to_file(cmd, temp_output_file, false);

    FILE *f = fopen(temp_output_file, "r");
    if(f) {
        fseek(f, 0, SEEK_END); long size = ftell(f); fclose(f);
        long max_status_bar_size = 70;
        if (size > 0 && size <= max_status_bar_size) {
            FILE *read_f = fopen(temp_output_file, "r");
            char buffer[max_status_bar_size + 2];
            size_t n = fread(buffer, 1, sizeof(buffer) - 1, read_f);
            fclose(read_f);
            buffer[n] = '\0';

            if (n > 0 && buffer[n-1] == '\n') {
                buffer[n-1] = '\0';
            }

            if(strchr(buffer, '\n') == NULL) {
                editor_set_status_msg(state, "Output: %s", buffer);
                remove(temp_output_file);
                free(temp_output_file);
                return;
            }
        }
        display_output_screen("--- COMMAND OUTPUT ---", temp_output_file);
        editor_set_status_msg(state, "Command '%s' executed.", cmd);
    } else {
        editor_set_status_msg(state, "Command executed, but no output.");
    }
    remove(temp_output_file);
    free(temp_output_file);
}

static int parse_compiler_args(char *args, char *argv[], int max_args) {
    int argc = 0;
    char *read = args;
    char *write = args;

    while (*read) {
        while (isspace((unsigned char)*read)) read++;
        if (!*read) break;
        if (argc == max_args) return -1;

        argv[argc++] = write;
        char quote = '\0';
        while (*read && (quote || !isspace((unsigned char)*read))) {
            if (!quote && (*read == '\'' || *read == '"')) {
                quote = *read++;
            } else if (quote && *read == quote) {
                quote = '\0';
                read++;
            } else if (*read == '\\' && quote != '\'') {
                read++;
                if (!*read) return -1;
                *write++ = *read++;
            } else {
                *write++ = *read++;
            }
        }
        if (quote) return -1;
        while (isspace((unsigned char)*read)) read++;
        *write++ = '\0';
    }

    return argc;
}

void compile_file(EditorState *state, char* args) {
    int ret;
    save_file(state);
    if (strcmp(state->buffer.filename, "[No Name]") == 0) {
        editor_set_status_msg(state, "Save the file with a name before compiling.");
        return;
    }
    char output_filename[300];
    strncpy(output_filename, state->buffer.filename, sizeof(output_filename) - 1);
    output_filename[sizeof(output_filename) - 1] = '\0';
    char *dot = strrchr(output_filename, '.'); if (dot) *dot = '\0';
    char args_copy[1024];
    a2_strlcpy(args_copy, args ? args : "", sizeof(args_copy));
    char *compiler_argv[1028];
    compiler_argv[0] = "gcc";
    compiler_argv[1] = state->buffer.filename;
    compiler_argv[2] = "-o";
    compiler_argv[3] = output_filename;
    int args_count = parse_compiler_args(args_copy, &compiler_argv[4], 1023);
    if (args_count < 0) {
        editor_set_status_msg(state, "Invalid compiler arguments.");
        return;
    }
    compiler_argv[4 + args_count] = NULL;

    char* temp_output_file = get_cache_filename("editor_compile_output.XXXXXX");
    if (!temp_output_file) {
        editor_set_status_msg(state, "Error creating temporary file path.");
        return;
    }

    int fd = mkstemp(temp_output_file);
    if(fd == -1) { 
        editor_set_status_msg(state, "Error creating temporary file."); 
        free(temp_output_file);
        return; 
    }
    close(fd);

    ret = run_argv_to_file(compiler_argv, temp_output_file, false);

    if (ret == 0) {
        char display_output_name[40];
        a2_strlcpy(display_output_name, output_filename, sizeof(display_output_name));
        editor_set_status_msg(state, "Compilation succeeded! Executable: %s", display_output_name);
        remove(temp_output_file);
    } else {
        display_output_screen("--- COMPILATION ERRORS ---", temp_output_file);
        remove(temp_output_file);
        editor_set_status_msg(state, "Compilation failed, see the errors");
    }
    free(temp_output_file);
}

void run_and_display_command(char *const argv[], const char* title) {
    char* temp_output_file = get_cache_filename("editor_cmd_output.XXXXXX");
    if (!temp_output_file) return;

    int fd = mkstemp(temp_output_file);
    if (fd == -1) {
        free(temp_output_file);
        return;
    }
    close(fd);

    run_argv_to_file(argv, temp_output_file, false);
    
    display_output_screen(title, temp_output_file);
    remove(temp_output_file);
    free(temp_output_file);
}

void diff_command(EditorState *state, const char *args) {
    char filename1[256] = {0}, filename2[256] = {0};
    if (sscanf(args, "%255s %255s", filename1, filename2) != 2) {
        editor_set_status_msg(state, "Usage: :diff <file1> <file2>");
        return;
    }
    char *const argv[] = {"git", "diff", "--no-index", "--", filename1, filename2, NULL};
    run_and_display_command(argv, "--- Differences ---");
}

void add_to_command_history(EditorState *state, const char* command) {
    if (strlen(command) == 0) return;
    if (state->input.history_count > 0 && strcmp(state->input.command_history[state->input.history_count - 1], command) == 0) return;
    if (state->input.history_count < MAX_COMMAND_HISTORY) {
        state->input.command_history[state->input.history_count++] = strdup(command);
    } else {
        free(state->input.command_history[0]);
        for (int i = 0; i < MAX_COMMAND_HISTORY - 1; i++) {
            state->input.command_history[i] = state->input.command_history[i + 1];
        }
        state->input.command_history[MAX_COMMAND_HISTORY - 1] = strdup(command);
    }
}

void copy_selection_to_clipboard(EditorState *state) {
    int copy_tool = 0;
    if (run_check_tool("wl-copy")) {
        copy_tool = 1;
    } else if (run_check_tool("xclip")) {
        copy_tool = 2;
    } else if (run_check_tool("xsel")) {
        copy_tool = 3;
    } else {
        editor_set_status_msg(state, "No clipboard utility found (wl-clipboard, xclip, or xsel).");
        return;
    }

    int start_line, start_col, end_line, end_col;
    if (state->cursor.selection_start_line < state->cursor.line ||
        (state->cursor.selection_start_line == state->cursor.line && state->cursor.selection_start_col <= state->cursor.col)) {
        start_line = state->cursor.selection_start_line;
        start_col = state->cursor.selection_start_col;
        end_line = state->cursor.line;
        end_col = state->cursor.col;
    } else {
        start_line = state->cursor.line;
        start_col = state->cursor.col;
        end_line = state->cursor.selection_start_line;
        end_col = state->cursor.selection_start_col;
    }

    size_t total_len = 0;
    for (int i = start_line; i <= end_line; i++) {
        total_len += strlen(state->buffer.lines[i]) + 1;
    }

    char* selected_text = malloc(total_len + 1);
    if (!selected_text) return;
    selected_text[0] = '\0';

    if (start_line == end_line) {
        int len = end_col - start_col;
        if (len > 0) {
            strncat(selected_text, state->buffer.lines[start_line] + start_col, len);
        }
    } else {
        strcat(selected_text, state->buffer.lines[start_line] + start_col);
        strcat(selected_text, "\n");
        for (int i = start_line + 1; i < end_line; i++) {
            strcat(selected_text, state->buffer.lines[i]);
            strcat(selected_text, "\n");
        }
        strncat(selected_text, state->buffer.lines[end_line], end_col);
    }

    if (copy_tool == 1) {
        run_cmd_feed_stdin(selected_text, strlen(selected_text), "wl-copy", NULL);
    } else if (copy_tool == 2) {
        run_cmd_feed_stdin(selected_text, strlen(selected_text), "xclip", "-selection", "clipboard", NULL);
    } else if (copy_tool == 3) {
        run_cmd_feed_stdin(selected_text, strlen(selected_text), "xsel", "--clipboard", "--input", NULL);
    }

    free(selected_text);
    editor_set_status_msg(state, "Copied to clipboard.");
}

void paste_from_clipboard(EditorState *state) {
    char *const wl_paste_argv[] = {"wl-paste", NULL};
    char *const xclip_argv[] = {"xclip", "-selection", "clipboard", "-o", NULL};
    char *const xsel_argv[] = {"xsel", "--clipboard", "--output", NULL};
    char *const *paste_argv = NULL;

    if (run_check_tool("wl-paste")) {
        paste_argv = wl_paste_argv;
    } else if (run_check_tool("xclip")) {
        paste_argv = xclip_argv;
    } else if (run_check_tool("xsel")) {
        paste_argv = xsel_argv;
    } else {
        editor_set_status_msg(state, "No clipboard utility found (wl-clipboard, xclip, or xsel).");
        return;
    }

    char* temp_filename = get_cache_filename("a2_paste.XXXXXX");
    if (!temp_filename) {
        editor_set_status_msg(state, "Error creating temp file path.");
        return;
    }

    int fd = mkstemp(temp_filename);
    if (fd == -1) { 
        editor_set_status_msg(state, "Error creating temp file.");
        free(temp_filename);
        return; 
    }
    close(fd);

    run_argv_to_file((char *const *)paste_argv, temp_filename, false);

    FILE *f = fopen(temp_filename, "r");
    if (!f) { 
        editor_set_status_msg(state, "Error reading from temp file.");
        remove(temp_filename); 
        free(temp_filename);
        return; 
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        remove(temp_filename);
        free(temp_filename);
        editor_set_status_msg(state, "Error measuring clipboard data.");
        return;
    }
    long size = ftell(f);
    if (size < 0 || (uintmax_t)size >= SIZE_MAX || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        remove(temp_filename);
        free(temp_filename);
        editor_set_status_msg(state, "Error measuring clipboard data.");
        return;
    }
    char *pasted_text = malloc((size_t)size + 1);
    if (!pasted_text) {
        fclose(f);
        remove(temp_filename);
        free(temp_filename);
        return;
    }
    size_t bytes_read = fread(pasted_text, 1, (size_t)size, f);
    fclose(f);
    if (bytes_read != (size_t)size) {
        free(pasted_text);
        remove(temp_filename);
        free(temp_filename);
        editor_set_status_msg(state, "Error reading clipboard data.");
        return;
    }
    pasted_text[size] = '\0';
    remove(temp_filename);
    free(temp_filename);

    if (state->cursor.yank_register) {
        free(state->cursor.yank_register);
    }
    state->cursor.yank_register = pasted_text;

    editor_paste(state);

    editor_set_status_msg(state, "Pasted from clipboard.");
}

void compile_and_view_assembly(EditorState *state) {
    if (strcmp(state->buffer.filename, "[No Name]") == 0) {
        editor_set_status_msg(state, "Save the file firts");
        return;        
    }
    
    char source_file[PATH_MAX];
    char asm_file[PATH_MAX];
    bool started_from_asm = false;
    
    char *dot = strrchr(state->buffer.filename, '.');
    if (dot && strcmp(dot, ".s") == 0) {
        // case 1, started with assembly
        started_from_asm = true;
        strncpy(asm_file, state->buffer.filename, PATH_MAX - 1);
        asm_file[PATH_MAX - 1] = '\0';
        
        // discover the name of the file, try .c
        strncpy(source_file, state->buffer.filename, PATH_MAX - 1);
        
        source_file[PATH_MAX - 1] = '\0';
        char *src_dot = strrchr(source_file, '.');
        if (src_dot) *src_dot = '\0';
        strcat(source_file, ".c");
        
        // verify if the source exist
        if (access(source_file, F_OK) != 0) {
            editor_set_status_msg(state, "Could not find the corresponding source file: %s", source_file);
            return;
        }
        
        // try to finding if the source is open in another window to save it
        EditorState *source_state = find_source_state_for_assembly(state->buffer.filename);
        if (source_state) {
            save_file(source_state);
        }
    } else {
        // case 2, started with .c, .cpp etc
        save_file(state);
        strncpy(source_file, state->buffer.filename, PATH_MAX - 1);
        
        source_file[PATH_MAX - 1] = '\0';
        
        strncpy(asm_file, state->buffer.filename, PATH_MAX -1);
        asm_file[PATH_MAX - 1] = '\0';
        char *asm_dot = strrchr(asm_file, '.');
        if (asm_dot) *asm_dot = '\0';
        strcat(asm_file, ".s");
    }
    
    // compilation commands
    // -S: compile only; -g: debug info (.loc); -fverbose-asm : commnets 
    int ret = run_cmd("gcc", "-S", "-g", "-fverbose-asm", source_file, "-o", asm_file, NULL);
    if (ret != 0) {
        editor_set_status_msg(state, "Compilation Failed! Check source."); 
        return;
    }
    
    // updating the windows
    if (started_from_asm) {
        // if we are in the assembly window, just reload
        load_file(state, asm_file);
        
        // we need to count the lines to create the maps
        int source_lines = 0;
        EditorState *src_state = find_source_state_for_assembly(asm_file);
        if (src_state) {
            // if the source is not open, manually count
            FILE *f = fopen(source_file, "r");
            if (f) {
                int ch;
                while(!feof(f)) {
                    ch = fgetc(f);
                    if(ch == '\n') source_lines++;
                }
                fclose(f);
            }
        }
        build_assembly_mappings(state, source_lines);
        editor_set_status_msg(state, "Assembly updated from source.");
    } else {
        // if we are in the source, open/focus in the assembly
        Workspace *ws = ACTIVE_WS;
        int target_idx = -1;
        
        if (ws->num_windows == 1) {
            ws->current_layout = LAYOUT_VERTICAL_SPLIT;
            create_new_window(NULL);
            target_idx = 1;
            ws->active_window_idx = 0; // keep the focus in the source
        } else {
            // search for an assembly if is already open
            for (int i = 0; i < ws->num_windows; i++) {
                if (ws->windows[i]->type == WINDOW_TYPE_EDITOR && strcmp(ws->windows[i]->state->buffer.filename, asm_file) == 0) {
                    target_idx = i;
                    break;
                }
            }
            // if not find, use the next
            if (target_idx == -1) {
                target_idx = (ws->active_window_idx + 1) % ws->num_windows;
            }
            
        }
        EditorWindow *jw_asm = ws->windows[target_idx];
        if (jw_asm->type == WINDOW_TYPE_EDITOR) {
            load_file(jw_asm->state, asm_file);
            build_assembly_mappings(jw_asm->state, state->buffer.num_lines);
            editor_set_status_msg(state, "Assembly generated.");
        }
        
    }
    
    recalculate_window_layout();
    redraw_all_windows();
}

void compile_and_view_llvm(EditorState *state) {
    if (strcmp(state->buffer.filename, "[No Name]") == 0) {
        editor_set_status_msg(state, "Save the file first");
        return;        
    }
    
    char source_file[PATH_MAX];
    char llvm_file[PATH_MAX];
    
    // Save the current file
    save_file(state);
    strncpy(source_file, state->buffer.filename, PATH_MAX - 1);
    
    // Define the .ll file name
    strncpy(llvm_file, state->buffer.filename, PATH_MAX - 1);
    char *dot = strrchr(llvm_file, '.');
    if (dot) *dot = '\0';
    strcat(llvm_file, ".ll");
    
    editor_set_status_msg(state, "Compiling to LLVM IR...");
    int ret = run_cmd("clang", "-S", "-emit-llvm", "-g", source_file, "-o", llvm_file, NULL);
    if (ret != 0) {
        editor_set_status_msg(state, "LLVM compilation failed!"); 
        return;
    }
    
    // Logic to open in a new window or focus if already open
    Workspace *ws = ACTIVE_WS;
    int target_idx = -1;
    
    for (int i = 0; i < ws->num_windows; i++) {
        if (ws->windows[i]->type == WINDOW_TYPE_EDITOR && strcmp(ws->windows[i]->state->buffer.filename, llvm_file) == 0) {
            target_idx = i;
            break;
        }
    }
    
    if (target_idx == -1) {
        // If there's only 1 window, split the screen
        if (ws->num_windows == 1) {
            ws->current_layout = LAYOUT_VERTICAL_SPLIT;
            create_new_window(llvm_file);
            target_idx = 1; // The newly created window
        } else {
            // Open in the next available window
            target_idx = (ws->active_window_idx + 1) % ws->num_windows;
            load_file(ws->windows[target_idx]->state, llvm_file);
        }
    } else {
        ACTIVE_WS->active_window_idx = target_idx;
        load_file(ws->windows[target_idx]->state, llvm_file);
    }

    // Build mapping for the LLVM state
    EditorWindow *jw_llvm = ws->windows[target_idx];
    if (jw_llvm->type == WINDOW_TYPE_EDITOR) {
        build_llvm_mappings(jw_llvm->state, state->buffer.num_lines);
    }
    
    editor_set_status_msg(state, "LLVM IR Generated and Mapped.");
    recalculate_window_layout();
    redraw_all_windows();
}
