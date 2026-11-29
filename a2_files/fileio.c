#include "fileio.h" // Include its own header
#include "defs.h" // For EditorState, etc.
#include "screen_ui.h" // For editor_redraw, display_output_screen
#include "lsp_client.h" // For lsp_did_save
#include "others.h" // For trim_whitespace, editor_find_unmatched_brackets
#include "command_execution.h" // For run_and_display_command
#include "direct_navigation.h"
#include "git_utils.h"
#include "window_management.h"
#include "cache.h"
#include "settings.h"
#include "base64.h"
#include "logger.h"
#include "local_history.h"
#include "plugin_engine.h"
#include "process_exec.h"


#include <limits.h> // For PATH_MAX
#include <errno.h> // For errno, ENOENT
#include <sys/stat.h> // For struct stat, stat
#include <ctype.h> // For tolower
#include <stdio.h> // For sscanf, fgets, fopen, fclose
#include <string.h> // For strncpy, strlen, strchr, strrchr, strcmp, strcspn
#include <stdlib.h> // For realpath, calloc, free, realloc
#include <libgen.h> // For dirname()
#include <unistd.h> // For getcwd()
#include <sys/wait.h>

// ===================================================================
// 3. File I/O & Handling
// ===================================================================

char* editor_buffer_to_string(EditorState *state) {
    size_t total_len = 0;
    for (int i = 0; i < state->buffer.num_lines; i++) {
        if (state->buffer.lines[i]) total_len += strlen(state->buffer.lines[i]) + 1;
    }
    char *buf = malloc(total_len + 1);
    if (!buf) return NULL;
    buf[0] = '\0';
    for (int i = 0; i < state->buffer.num_lines; i++) {
        if (state->buffer.lines[i]) {
            strcat(buf, state->buffer.lines[i]);
            strcat(buf, "\n");
        }
    }
    return buf;
}

bool perform_smart_merge(EditorState *state) {
    char *tmp_current = get_cache_filename("a2_merge_current.tmp");
    char *tmp_base = get_cache_filename("a2_merge_base.tmp");
    char *tmp_disk = get_cache_filename("a2_merge_disk.tmp");

    if (!tmp_current || !tmp_base || !tmp_disk) {
        if (tmp_current) free(tmp_current);
        if (tmp_base) free(tmp_base);
        if (tmp_disk) free(tmp_disk);
        return false;
    }

    char *current_str = editor_buffer_to_string(state);
    FILE *f = fopen(tmp_current, "w"); 
    if (f) { fputs(current_str ? current_str : "", f); fclose(f); }
    if (current_str) free(current_str);

    f = fopen(tmp_base, "w"); 
    if (f) { fputs(state->buffer.shadow_copy ? state->buffer.shadow_copy : "", f); fclose(f); }

    int code = run_cmd_to_file(tmp_disk, "git", "merge-file", "-p", tmp_current, tmp_base, state->buffer.filename, NULL);
    if (code >= 0) {
            // Save original filename to restore it after loading merged content
            char original_filename[256];
            snprintf(original_filename, sizeof(original_filename), "%s", state->buffer.filename);

            if (code > 0) {
                ui_show_message("CONFLICT DETECTED", "Entering War Room mode!\nLeft: BASE | Center: RESULT | Right: DISK\nUse '[' and ']' to navigate, 'm' (mine) or 't' (theirs) to resolve.");
                
                Workspace *ws = ACTIVE_WS;
                ws->current_layout = LAYOUT_VERTICAL_SPLIT;
                
                // 1. Result (Center) - Load merged content into the ACTIVE buffer
                load_file_core(state, tmp_disk);
                // Restore the original filename so we don't save to the temp file!
                snprintf(state->buffer.filename, sizeof(state->buffer.filename), "%s", original_filename);
                
                // 2. Mine/Base (Left) - Create a TEMPORARY window for context
                create_new_window(NULL); 
                EditorState *base_state = ACTIVE_WS->windows[ACTIVE_WS->active_window_idx]->state;
                load_file_core(base_state, tmp_base);
                strcpy(base_state->buffer.filename, "[BASE VERSION]"); 
                move_window_to_position(0); 
                
                // 3. Theirs/Disk (Right)
                create_new_window(NULL);
                EditorState *disk_state = ACTIVE_WS->windows[ACTIVE_WS->active_window_idx]->state;
                load_file_core(disk_state, original_filename); 
                strcpy(disk_state->buffer.filename, "[DISK VERSION]"); 
                
                ws->active_window_idx = 1;
                editor_jump_to_conflict(ws->windows[1]->state, true);
            } else {
                ui_show_message("MERGE SUCCESSFUL", "Your changes and external changes were merged successfully.");
                load_file_core(state, tmp_disk);
                // Restore the original filename so we don't save to the temp file!
                snprintf(state->buffer.filename, sizeof(state->buffer.filename), "%s", original_filename);
            }            
            state->buffer.modified = true;
            // IMPORTANT: Update shadow_copy to the new common ancestor (what was just on disk)
            // so future saves are compared correctly.
            if(state->buffer.shadow_copy) free(state->buffer.shadow_copy);
            state->buffer.shadow_copy = editor_buffer_to_string(state);
        }

    remove(tmp_current); remove(tmp_base); remove(tmp_disk);
    free(tmp_current); free(tmp_base); free(tmp_disk);
    
    return true;
}

// Returns true if the disk file matches the baseline shadow_copy
bool file_content_matches_shadow_copy(const char *filename, const char *shadow_copy) {
    if (!shadow_copy) return false;
    FILE *f = fopen(filename, "r");
    // Treat unreadable or missing files as mismatches so smart save cannot skip its warning.
    if (!f) return false;
    
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    long size = ftell(f);
    if (size < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return false;
    }
    
    if (size != (long)strlen(shadow_copy)) {
        fclose(f);
        return false;
    }
    
    char *buf = malloc((size_t)size + 1);
    if (!buf) { fclose(f); return false; }
    
    size_t read_bytes = fread(buf, 1, size, f);
    buf[read_bytes] = '\0';
    bool read_ok = read_bytes == (size_t)size && !ferror(f);
    fclose(f);
    
    bool matches = read_ok && strcmp(buf, shadow_copy) == 0;
    free(buf);
    return matches;
}

// Returns true if the buffer has any conflict markers
bool editor_has_conflicts(EditorState *state) {
    for (int i = 0; i < state->buffer.num_lines; i++) {
        if (state->buffer.lines[i] && strncmp(state->buffer.lines[i], "<<<<<<<", 7) == 0) return true;
    }
    return false;
}

// Navigates to the next or previous conflict marker
void editor_jump_to_conflict(EditorState *state, bool next) {
    // Avoid modulo by zero when a resolution removes every buffer line.
    if (state->buffer.num_lines <= 0) {
        state->cursor.line = 0;
        editor_set_status_msg(state, "No more conflicts found.");
        return;
    }
    int start = state->cursor.line + (next ? 1 : -1);
    for (int i = 0; i < state->buffer.num_lines; i++) {
        int idx = (start + (next ? i : -i) + state->buffer.num_lines) % state->buffer.num_lines;
        if (state->buffer.lines[idx] && strncmp(state->buffer.lines[idx], "<<<<<<<", 7) == 0) {
            state->cursor.line = idx;
            state->cursor.col = 0;
            state->cursor.ideal_col = 0;
            editor_set_status_msg(state, "Conflict found!");
            return;
        }
    }
    editor_set_status_msg(state, "No more conflicts found.");
}

// Resolves the conflict block at cursor
void editor_resolve_conflict_interactive(EditorState *state, char choice) {
    int start = -1, mid = -1, end = -1;

    // Scan up for start
    for (int i = state->cursor.line; i >= 0; i--) {
        if (state->buffer.lines[i] && strncmp(state->buffer.lines[i], "<<<<<<<", 7) == 0) { start = i; break; }
        if (i < state->cursor.line - 100) break;
    }
    // Scan down for mid and end
    if (start != -1) {
        for (int i = start; i < state->buffer.num_lines; i++) {
            if (state->buffer.lines[i] && strncmp(state->buffer.lines[i], "=======", 7) == 0) mid = i;
            if (state->buffer.lines[i] && strncmp(state->buffer.lines[i], ">>>>>>>", 7) == 0) { end = i; break; }
            if (i > start + 200) break;
        }
    }

    if (start == -1 || mid == -1 || end == -1) {
        editor_set_status_msg(state, "Cursor is not inside a conflict block!");
        return;
    }

    push_undo(state);
    if (choice == 'm') { // KEEP MINE
        for (int i = end; i >= mid; i--) editor_delete_specific_line(state, i);
        editor_delete_specific_line(state, start);
    } else if (choice == 't') { // KEEP THEIRS
        for (int i = mid; i >= start; i--) editor_delete_specific_line(state, i);
        editor_delete_specific_line(state, end - (mid - start + 1));
    }

    // Keep the editor's one-line minimum after removing a complete conflict block.
    if (state->buffer.num_lines == 0) {
        state->buffer.lines[0] = calloc(1, 1);
        if (!state->buffer.lines[0]) {
            editor_set_status_msg(state, "Could not preserve an empty buffer after conflict resolution.");
            return;
        }
        state->buffer.num_lines = 1;
    }
    state->buffer.modified = true;
    mark_all_lines_dirty(state);
    
    // Jump to next if exists
    editor_jump_to_conflict(state, true);

    // If no more conflicts, clean up the War Room auxiliary windows
    if (!editor_has_conflicts(state)) {
        Workspace *ws = ACTIVE_WS;
        // Search and close windows with pseudo-names
        for (int i = 0; i < ws->num_windows; i++) {
            EditorWindow *jw = ws->windows[i];
            if (jw->type == WINDOW_TYPE_EDITOR && jw->state &&
                (strcmp(jw->state->buffer.filename, "[BASE VERSION]") == 0 || 
                 strcmp(jw->state->buffer.filename, "[DISK VERSION]") == 0)) {
                
                // We use a internal-like close logic to avoid interactive prompts
                // and because these are pseudo-files without modifications anyway.
                EditorWindow *win_to_close = ws->windows[i];
                for (int k = i; k < ws->num_windows - 1; k++) {
                    ws->windows[k] = ws->windows[k+1];
                }
                ws->num_windows--;
                if (ws->active_window_idx >= ws->num_windows) ws->active_window_idx = ws->num_windows - 1;
                free_editor_window(win_to_close);
                i--; // Re-check current index as it now has a new window
            }
        }
        recalculate_window_layout();
        redraw_all_windows();
        editor_set_status_msg(state, "All conflicts resolved. War Room closed.");
    }
}

// Helper function to determine syntax file based on extension
const char * get_syntax_file_from_extension(const char* filename) {
    const char* ext = strrchr(filename, '.');
    if (!ext) return NULL; // Default to no syntax highlighting
    
    if (strcmp(ext, ".c") == 0 || strcmp(ext, ".h") == 0)
        return "c.syntax";
    else if (strcmp(ext, ".cpp") == 0 || strcmp(ext, ".hpp") == 0 || strcmp(ext, ".cxx") == 0 || strcmp(ext, ".hxx") == 0)
        return "cpp.syntax";
    else if (strcmp(ext, ".py") == 0)
        return "python.syntax";
    else if (strcmp(ext, ".php") == 0)
        return "php.syntax";
    else if (strcmp(ext, ".js") == 0)
        return "javascript.syntax";
    else if (strcmp(ext, ".java") == 0)
        return "java.syntax";
    else if (strcmp(ext, ".ts") == 0)
        return "typescript.syntax";
    else if (strcmp(ext, ".html") == 0 || strcmp(ext, ".htm") == 0)
        return "html.syntax";
    else if (strcmp(ext, ".css") == 0)
        return "css.syntax";
    else if (strcmp(ext, ".rb") == 0)
        return "ruby.syntax";
    else if (strcmp(ext, ".rs") == 0)
        return "rust.syntax";
    else if (strcmp(ext, ".go") == 0)
        return "go.syntax";
    else if (strcmp(ext, ".s") == 0 || strcmp(ext, ".asm") == 0)
        return "assembly.syntax";
    
    return NULL; // Default to no syntax highlighting for unknown extensions
}

void asm_convert_file(EditorState *state, const char *filename) {
    if (strcmp(state->buffer.filename, "[No Name]") == 0) {
        editor_set_status_msg(state, "No name file. Save with :w <filename>");
        return;
    }
    char output_filename[PATH_MAX];
    // Reject paths that cannot fit before deriving the assembly output name.
    if (strlen(filename) >= sizeof(output_filename)) {
        editor_set_status_msg(state, "Output path is too long for assembly conversion.");
        return;
    }
    a2_strlcpy(output_filename, filename, sizeof(output_filename));
    
    char *dot = strrchr(output_filename, '.');
    if (dot && dot != output_filename) {
        *dot = '\0';
    }
    size_t output_len = strlen(output_filename);
    if (output_len + sizeof(".s") > sizeof(output_filename)) {
        editor_set_status_msg(state, "Output path is too long for assembly conversion.");
        return;
    }
    memcpy(output_filename + output_len, ".s", sizeof(".s"));
    
    // Pass optimization before the input and bind -o to the generated file.
    char *const cmd[] = {"gcc", "-S", "-O0", (char*)filename, "-o", output_filename, NULL};
    create_generic_terminal_window(cmd);
    
}

static void expand_home_path(const char *filename, char *expanded, size_t size) {
    const char *home = getenv("HOME");
    if (filename[0] == '~' && (filename[1] == '/' || filename[1] == '\0') && home) {
        snprintf(expanded, size, "%s%s", home, filename + 1);
    } else {
        a2_strlcpy(expanded, filename, size);
    }
}

void load_file_core(EditorState *state, const char *filename) {
    if (state->buffer.is_image) {
        delete_kitty_image(state->buffer.kitty_image_id);
        state->buffer.is_image = false;
    }
    
    // Reset cursor when loading a new file
    state->cursor.line = 0;
    state->cursor.col = 0;
    state->view.top_line = 0;
    state->view.left_col = 0;
    for (int i = 0; i < state->buffer.num_lines; i++) { if(state->buffer.lines[i]) free(state->buffer.lines[i]); state->buffer.lines[i] = NULL; }
    state->buffer.num_lines = 0;
    strncpy(state->buffer.filename, filename, sizeof(state->buffer.filename) - 1);
    state->buffer.filename[sizeof(state->buffer.filename) - 1] = '\0';

    char expanded_filename[PATH_MAX];
    expand_home_path(filename, expanded_filename, sizeof(expanded_filename));

    char absolute_path[PATH_MAX];
    if (realpath(expanded_filename, absolute_path) == NULL) {
        // If realpath fails, use the expanded filename
        a2_strlcpy(absolute_path, expanded_filename, sizeof(absolute_path));
    }

    for (int i = 0; i < state->buffer.num_lines; i++) { if(state->buffer.lines[i]) free(state->buffer.lines[i]); state->buffer.lines[i] = NULL; }
    state->buffer.num_lines = 0;
    a2_strlcpy(state->buffer.filename, absolute_path, sizeof(state->buffer.filename));
    
    state->buffer.is_image = false;
    char *ext = strrchr(absolute_path, '.');
    if (ext && (strcmp(ext, ".png") == 0 || strcmp(ext, ".jpg") == 0 || strcmp(ext, ".jpeg") == 0 || strcmp(ext, ".webp") == 0)) {
        state->buffer.is_image = true;
        state->buffer.image_transmitted = false;
        state->buffer.kitty_image_id = (uint32_t)(rand() % 1000000 + 1);
        // Reset text-only metadata when switching a modified buffer to an image.
        state->buffer.modified = false;
        state->buffer.last_mod_time = get_file_mod_time(absolute_path);
        free(state->buffer.shadow_copy);
        state->buffer.shadow_copy = NULL;
        state->buffer.image_is_visible = false;
        state->buffer.is_dirty = true;
        state->buffer.lines[0] = strdup(" "); // Dummy line
        if (!state->buffer.lines[0]) {
            state->buffer.is_image = false;
            state->buffer.num_lines = 0;
            return;
        }
        state->buffer.num_lines = 1;
        editor_set_status_msg(state, "Image loaded: %s", absolute_path);
        
        return;
    }

    // Open the expanded path so filenames beginning with '~' resolve correctly.
    FILE *file = fopen(absolute_path, "r");
    if (file) {
        char line[MAX_LINE_LEN];
        while (fgets(line, sizeof(line), file) && state->buffer.num_lines < MAX_LINES) {
            line[strcspn(line, "\n")] = 0;
            state->buffer.lines[state->buffer.num_lines] = strdup(line);
            if (!state->buffer.lines[state->buffer.num_lines]) { fclose(file); return; }
            state->buffer.num_lines++;
        }
        fclose(file);
        editor_set_status_msg(state, "%s loaded", filename);
    } else {
        if (errno == ENOENT) {
            state->buffer.lines[0] = calloc(1, 1);
            if (!state->buffer.lines[0]) return; 
            state->buffer.num_lines = 1;
            editor_set_status_msg(state, "New file: \"%s\"", filename);
        } else {
            editor_set_status_msg(state, "Error opening file: %s", strerror(errno));
        }
    }

    if (state->buffer.num_lines == 0) {
        state->buffer.lines[0] = calloc(1, 1);
        state->buffer.num_lines = 1;
    }
    state->cursor.line = load_last_line(absolute_path);
    if (state->cursor.line >= state->buffer.num_lines) {
        state->cursor.line = state->buffer.num_lines > 0 ? state->buffer.num_lines - 1 : 0;
    }
    if (state->cursor.line < 0) {
        state->cursor.line = 0;
    }
    state->cursor.col = 0;
    state->cursor.ideal_col = 0;
    state->view.top_line = state->cursor.line;
    state->view.left_col = 0;
    state->buffer.modified = false;
    state->buffer.last_mod_time = get_file_mod_time(state->buffer.filename);
    editor_find_unmatched_brackets(state);
    mark_all_lines_dirty(state);

    if (state->buffer.shadow_copy) free(state->buffer.shadow_copy);
    state->buffer.shadow_copy = editor_buffer_to_string(state);
    editor_update_git_gutter(state);
}

void load_file(EditorState *state, const char *filename) {
    char expanded_filename[PATH_MAX];
    // Expand home paths before checking for recovery files and recording history.
    expand_home_path(filename, expanded_filename, sizeof(expanded_filename));
    filename = expanded_filename;

    editor_update_git_branch(state);
    // Save the previous filename before loading a new one
    if (strcmp(state->buffer.filename, filename) != 0) {
        snprintf(state->buffer.previous_filename, sizeof(state->buffer.previous_filename), "%s", state->buffer.filename);
    }
    add_to_file_history(state, filename);

    // Add the file's directory to the directory history
    char *path_copy = strdup(filename);
    if (path_copy) {
        char *dir = dirname(path_copy);
        if (dir) {
            if (strcmp(dir, ".") == 0) {
                char cwd[PATH_MAX];
                if (getcwd(cwd, sizeof(cwd)) != NULL) {
                    update_directory_access(state, cwd);
                }
            } else {
                update_directory_access(state, dir);
            }
        }
        free(path_copy);
    }

	if (strstr(filename, AUTO_SAVE_EXTENSION) == NULL) {
		// Leave room for the recovery suffix on a full-length path.
		char sv_filename[PATH_MAX + 10];
		snprintf(sv_filename, sizeof(sv_filename), "%s%s", filename, AUTO_SAVE_EXTENSION);
		struct stat st;
		if (stat(sv_filename, &st) == 0) {
		    handle_file_recovery(state, filename, sv_filename);
		    return;
		}
	}
	load_file_core(state, filename);
    const char * syntax_file = get_syntax_file_from_extension(filename);
    load_syntax_file(state, syntax_file);
    local_history_take_snapshot(state, "File Opened");
}

void save_file(EditorState *state) {
    if (state->buffer.is_image) {
        editor_set_status_msg(state, "Cannot save an image file as text.");
        return;
    }
    if (strcmp(state->buffer.filename, "[No Name]") == 0) { 
        editor_set_status_msg(state, "No file name. Use :w <filename>"); 
        return; 
    } 

    // --- CONFLICT SAFETY LOCK ---
    if (editor_has_conflicts(state)) {
        ui_show_message("CONFLICTS PENDING", "You cannot save a file with conflict markers!\nPlease resolve them (use 'm' or 't') before saving.");
        editor_jump_to_conflict(state, true);
        return;
    }

    // Initialize shadow_copy if missing (e.g. file was already open)
    if (state->buffer.shadow_copy == NULL && access(state->buffer.filename, F_OK) == 0) {
        FILE *f = fopen(state->buffer.filename, "r");
        if (f) {
            fseek(f, 0, SEEK_END);
            long size = ftell(f);
            fseek(f, 0, SEEK_SET);
            state->buffer.shadow_copy = malloc(size + 1);
            if (state->buffer.shadow_copy) {
                size_t n = fread(state->buffer.shadow_copy, 1, size, f);
                state->buffer.shadow_copy[n] = '\0';
            }
            fclose(f);
        }
    }

    // --- DISCREPANCY DETECTION (SMART SAVE) ---
    if (global_config.smart_save_enabled && state->buffer.shadow_copy != NULL) {
        // DO NOT check for discrepancies in temporary pseudo-windows
        if (strncmp(state->buffer.filename, "[", 1) != 0) {
            bool is_new_target = state->buffer.last_mod_time == 0 &&
                                 access(state->buffer.filename, F_OK) != 0 && errno == ENOENT;
            // A still-missing new file is not an external modification.
            if (!file_content_matches_shadow_copy(state->buffer.filename, state->buffer.shadow_copy) &&
                !is_new_target) {
            
            // Build conflict resolution UI
            WINDOW *win = ACTIVE_WS->windows[ACTIVE_WS->active_window_idx]->win;
            int rows, cols; getmaxyx(win, rows, cols);
            int win_h = 9; int win_w = 65;
            int win_y = (rows - win_h) / 2; int win_x = (cols - win_w) / 2;
            
            WINDOW *dialog_win = newwin(win_h, win_w, win_y, win_x);
            if (!dialog_win) {
                editor_set_status_msg(state, "Cannot display save conflict dialog; save cancelled.");
                return;
            }
            keypad(dialog_win, TRUE);
            wbkgd(dialog_win, COLOR_PAIR(9));
            box(dialog_win, 0, 0);
            
            wattron(dialog_win, A_BOLD);
            mvwprintw(dialog_win, 1, 2, " FILE CHANGED ON DISK! ");
            wattroff(dialog_win, A_BOLD);
            mvwprintw(dialog_win, 2, 2, "A discrepancy was detected between your buffer and the file.");
            mvwprintw(dialog_win, 4, 4, "(M)erge (Smart) - Combine changes using git");
            mvwprintw(dialog_win, 5, 4, "(O)verwrite    - Force your version over disk");
            mvwprintw(dialog_win, 6, 4, "(D)iff         - View side-by-side differences");
            mvwprintw(dialog_win, 7, 4, "(C)ancel       - Return to editor without saving");
            wrefresh(dialog_win);
            
            bool decided = false;
            while (!decided) {
                wint_t ch;
                wget_wch(dialog_win, &ch);
                ch = tolower(ch);
                
                if (ch == 'm') {
                    delwin(dialog_win); redraw_all_windows();
                    perform_smart_merge(state);
                    editor_set_status_msg(state, "Merge attempted. Resolve markers and save again.");
                    return;
                } else if (ch == 'o') {
                    decided = true; // Exit loop and proceed to save logic below
                } else if (ch == 'd') {
                    delwin(dialog_win); redraw_all_windows();
                    char *tmp_current = get_cache_filename("a2_diff_current.tmp");
                    if (tmp_current) {
                        char *current_str = editor_buffer_to_string(state);
                        FILE *f = fopen(tmp_current, "w");
                        if (f) { fputs(current_str ? current_str : "", f); fclose(f); }
                        if (current_str) free(current_str);
                        char diff_cmd[PATH_MAX * 2 + 100];
                        snprintf(diff_cmd, sizeof(diff_cmd), "git diff --no-index -- \"%s\" \"%s\"", state->buffer.filename, tmp_current);
                        run_and_display_command(diff_cmd, "--- DISK vs CURRENT BUFFER ---");
                        remove(tmp_current); free(tmp_current);
                    }
                    return;
                } else if (ch == 'c' || ch == 27) {
                    delwin(dialog_win); redraw_all_windows();
                    editor_set_status_msg(state, "Save cancelled.");
                    return;
                }
            }
            delwin(dialog_win); redraw_all_windows();
        }
    }
    
    // --- ACTUAL FILE SAVING LOGIC (ATOMIC) ---
    char temp_filename[PATH_MAX + 10];
    snprintf(temp_filename, sizeof(temp_filename), "%s.tmp", state->buffer.filename);
    FILE *file = fopen(temp_filename, "w");
    if (file) {
        struct stat original_stat;
        bool have_original_stat = stat(state->buffer.filename, &original_stat) == 0;
        if (!have_original_stat && errno != ENOENT) {
            int stat_error = errno;
            fclose(file);
            remove(temp_filename);
            editor_set_status_msg(state, "Error checking file permissions: %s", strerror(stat_error));
            return;
        }

        errno = 0;
        bool write_ok = true;
        int write_error = 0;
        for (int i = 0; i < state->buffer.num_lines; i++) {
            if (state->buffer.lines[i] && fprintf(file, "%s\n", state->buffer.lines[i]) < 0) {
                write_ok = false;
                write_error = errno ? errno : EIO;
                break;
            }
        }

        // Preserve ownership before mode because chown may clear set-ID bits.
        if (write_ok && have_original_stat) {
            struct stat temp_stat;
            if (fstat(fileno(file), &temp_stat) != 0) {
                write_ok = false;
                write_error = errno;
            } else if ((temp_stat.st_uid != original_stat.st_uid ||
                        temp_stat.st_gid != original_stat.st_gid) &&
                       fchown(fileno(file), original_stat.st_uid, original_stat.st_gid) != 0) {
                write_ok = false;
                write_error = errno;
            }
        }
        if (write_ok && have_original_stat &&
            fchmod(fileno(file), original_stat.st_mode & 07777) != 0) {
            write_ok = false;
            write_error = errno;
        }
        
        // Do not replace the original unless every write and sync succeeds.
        if (fflush(file) != 0) {
            write_ok = false;
            if (!write_error) write_error = errno ? errno : EIO;
        } else if (fsync(fileno(file)) != 0) {
            write_ok = false;
            if (!write_error) write_error = errno ? errno : EIO;
        }
        if (fclose(file) != 0) {
            write_ok = false;
            if (!write_error) write_error = errno ? errno : EIO;
        }
        if (!write_ok) {
            remove(temp_filename);
            editor_set_status_msg(state, "Error writing file: %s", strerror(write_error ? write_error : EIO));
            return;
        }
        
        // Atomically replace the original file
        if (rename(temp_filename, state->buffer.filename) != 0) {
            editor_set_status_msg(state, "Error saving: %s", strerror(errno));
            remove(temp_filename);
            return;
        }
        
        // Finalize standard save by removing the backup file AFTER atomic save succeeds
        char auto_save_filename[PATH_MAX + 10];
        snprintf(auto_save_filename, sizeof(auto_save_filename), "%s%s", state->buffer.filename, AUTO_SAVE_EXTENSION);
        if (remove(auto_save_filename) != 0 && errno != ENOENT) {
            A2_LOG(LOG_WARN, TAG_FS, "Could not remove auto-save file %s: %s", auto_save_filename, strerror(errno));
        }
        
        char display_filename[64]; 
        strncpy(display_filename, basename(state->buffer.filename), sizeof(display_filename) - 1);
        display_filename[sizeof(display_filename) - 1] = '\0';
        editor_set_status_msg(state, "%s written", display_filename);
        
        state->buffer.modified = false;
        state->buffer.last_mod_time = get_file_mod_time(state->buffer.filename);
        
        // Sync Shadow Copy
        if (state->buffer.shadow_copy) free(state->buffer.shadow_copy);
        state->buffer.shadow_copy = editor_buffer_to_string(state);
        editor_update_git_gutter(state);

        local_history_take_snapshot(state, "Manual Save");

        if (state->lsp.enabled) lsp_did_save(state);

        plugin_engine_trigger_event(state, A2_EVENT_BUFFER_SAVED, (void*)state->buffer.filename);
    } else { 
        // --- SUDO SAVE FALLBACK ---
        if (errno == EACCES) {
           A2_LOG(LOG_WARN, TAG_FS, "Permission denied for %s. Prompting for sudo save.", state->buffer.filename);
           if (ui_confirm("Permission denied. Save with sudo?")) {
               char *temp_sudo_filename = get_cache_filename("a2_sudo_save.XXXXXX");
               if (!temp_sudo_filename) return;
               int fd = mkstemp(temp_sudo_filename);
               if (fd == -1) { free(temp_sudo_filename); return; }
               FILE *temp_file = fdopen(fd, "w");
               if (!temp_file) { close(fd); remove(temp_sudo_filename); free(temp_sudo_filename); return; }
               for (int i = 0; i < state->buffer.num_lines; i++) { if (state->buffer.lines[i]) fprintf(temp_file, "%s\n", state->buffer.lines[i]); }
               fflush(temp_file);
               fsync(fileno(temp_file));
               fclose(temp_file);
               
               // Use cat to write to sudo tee, this will unfortunately overwrite in place rather than atomic rename
               // because sudo mv might have issues across mount points. 
               char command[PATH_MAX * 2 + 50];
               snprintf(command, sizeof(command), "cat \"%s\" | sudo tee \"%s\" > /dev/null", temp_sudo_filename, state->buffer.filename);
               
               def_prog_mode(); endwin();
               int ret = run_shell_command(command);
               reset_prog_mode(); refresh(); redraw_all_windows();
               
               remove(temp_sudo_filename); free(temp_sudo_filename);
               
               if (ret == 0) {
                   state->buffer.modified = false;
                   state->buffer.last_mod_time = get_file_mod_time(state->buffer.filename);
                   
                   // Sync Shadow Copy
                   if (state->buffer.shadow_copy) free(state->buffer.shadow_copy);
                   state->buffer.shadow_copy = editor_buffer_to_string(state);
                   editor_update_git_gutter(state);

                   if (state->lsp.enabled) lsp_did_save(state);
                   editor_set_status_msg(state, "'%s' saved with sudo.", basename(state->buffer.filename));
                   
                   char auto_save_filename[PATH_MAX];
                   snprintf(auto_save_filename, sizeof(auto_save_filename), "%s%s", state->buffer.filename, AUTO_SAVE_EXTENSION);
                   remove(auto_save_filename);
               } else {
                   editor_set_status_msg(state, "sudo save failed.");
               }
           } else {
               editor_set_status_msg(state, "Sudo save cancelled.");
           }
        } else {
            editor_set_status_msg(state, "Error saving: %s", strerror(errno));
        }
    } 
}
}
void auto_save(EditorState *state) {
    if (strcmp(state->buffer.filename, "[No Name]") == 0) return;
    if (!state->buffer.modified) return;

    char auto_save_filename[PATH_MAX + 10];
    snprintf(auto_save_filename, sizeof(auto_save_filename), "%s%s", state->buffer.filename, AUTO_SAVE_EXTENSION);

    FILE *file = fopen(auto_save_filename, "w");
    if (file) {
        // Report autosave write failures instead of silently keeping a partial recovery file.
        errno = 0;
        bool write_ok = true;
        for (int i = 0; i < state->buffer.num_lines; i++) {
            if (state->buffer.lines[i]) {
                if (fprintf(file, "%s\n", state->buffer.lines[i]) < 0) {
                    write_ok = false;
                    break;
                }
            }
        }
        if (fflush(file) != 0) write_ok = false;
        if (fclose(file) != 0) write_ok = false;
        if (!write_ok) {
            A2_LOG(LOG_ERROR, TAG_FS, "Auto-save write failed for %s: %s", auto_save_filename, strerror(errno ? errno : EIO));
        }
    } else {
        A2_LOG(LOG_ERROR, TAG_FS, "Auto-save failed to open %s: %s", auto_save_filename, strerror(errno));
    }
}

time_t get_file_mod_time(const char *filename) {
    struct stat attr;
    if (stat(filename, &attr) == 0) {
        return attr.st_mtime;
    }
    return 0;
}

void check_external_modification(EditorState *state) {
    if (strcmp(state->buffer.filename, "[No Name]") == 0 || state->buffer.last_mod_time == 0) {
        return;
    }

    time_t on_disk_mod_time = get_file_mod_time(state->buffer.filename);

    if (on_disk_mod_time != 0 && on_disk_mod_time != state->buffer.last_mod_time) {
        bool decision = false;
        if (state->buffer.modified) {
            decision = ui_confirm("File on disk changed! Discard your changes and reload?");
        } else {
            decision = ui_confirm("File on disk changed. Reload?");
        }

        if (decision) {
            // Force reloading the file from disk
            load_file_core(state, state->buffer.filename);
            const char* syntax_file = get_syntax_file_from_extension(state->buffer.filename);
            load_syntax_file(state, syntax_file);
            editor_set_status_msg(state, "File reloaded from disk.");
        } else {
            // If the user chooses "no", we just update the modification time
            // to avoid asking again, keeping the in-memory version.
            state->buffer.last_mod_time = on_disk_mod_time;
            editor_set_status_msg(state, "Reload cancelled. In-memory version kept.");
        }
    }
}

void editor_reload_file(EditorState *state) {
    if (strcmp(state->buffer.filename, "[No Name]") == 0) {
        editor_set_status_msg(state, "No file name to reload.");
        return;
    }
    
    time_t on_disk_mod_time = get_file_mod_time(state->buffer.filename);
    
    if (state->buffer.modified && on_disk_mod_time != 0 && on_disk_mod_time != state->buffer.last_mod_time) {
        // Use status message instead of interactive dialog
        editor_set_status_msg(state, 
                 "Warning: File changed on disk! Use :rc! to force reload.");
        return;
    }
    
    // Reload the file normally
    load_file(state, state->buffer.filename);
    editor_set_status_msg(state, "File reloaded.");
}

void load_syntax_file(EditorState *state, const char *filename) {
    // Clear existing syntax rules before loading new ones
    if (state->buffer.syntax_rules) {
        for (int i = 0; i < state->buffer.num_syntax_rules; i++) {
            free(state->buffer.syntax_rules[i].word);
        }
        free(state->buffer.syntax_rules);
        state->buffer.syntax_rules = NULL;
        state->buffer.num_syntax_rules = 0;
    }
    memset(state->buffer.comment_line, 0, sizeof(state->buffer.comment_line));
    memset(state->buffer.comment_block_start, 0, sizeof(state->buffer.comment_block_start));
    memset(state->buffer.comment_block_end, 0, sizeof(state->buffer.comment_block_end));

    if (!filename) {
        return; // No syntax file to load, just clear old rules.
    }

    char path[PATH_MAX];
    FILE *file = NULL;

    // 1. Try path relative to executable (for development/portable builds)
    if (executable_dir[0] != '\0') {
        int sn = snprintf(path, sizeof(path), "%s/syntaxes/%s", executable_dir, filename);
        if (sn > 0 && sn < (int)sizeof(path))
            file = fopen(path, "r");
    }

    // 2. If not found, try relative to current working directory
    if (!file) {
        snprintf(path, sizeof(path), "syntaxes/%s", filename);
        file = fopen(path, "r");
    }

    // 3. Try user local folder (~/.a2/syntaxes/<file>)
    if (!file) {
        const char *home = getenv("HOME");
        if (home) {
            snprintf(path, sizeof(path), "%s/.a2/syntaxes/%s", home, filename);
            file = fopen(path, "r");
        }
    }

    // 4. Try system-wide install path (/usr/local/share/a2/syntaxes/<file>)
    if (!file) {
        snprintf(path, sizeof(path), "/usr/local/share/a2/syntaxes/%s", filename);
        file = fopen(path, "r");
    }
    
    // 5. Final fallback to just the filename in the CWD
    if (!file) {
        file = fopen(filename, "r");
    }

    if (!file) {
        // Not an error, many files won't have a syntax file.
        return;
    }

    char line_buffer[256];
    while (fgets(line_buffer, sizeof(line_buffer), file)) {
        if (line_buffer[0] == '#' || line_buffer[0] == '\n' || line_buffer[0] == '\r') continue;

        line_buffer[strcspn(line_buffer, "\r\n")] = 0;

        char *colon = strchr(line_buffer, ':');
        if (!colon) continue;

        *colon = '\0'; 
        
        char *type_str = trim_whitespace(line_buffer);
        char *word_str = trim_whitespace(colon + 1);

        if (strlen(type_str) == 0 || strlen(word_str) == 0) continue;

        if (strcmp(type_str, "COMMENT_LINE") == 0) {
            strncpy(state->buffer.comment_line, word_str, sizeof(state->buffer.comment_line) - 1);
            continue;
        } else if (strcmp(type_str, "COMMENT_BLOCK_START") == 0) {
            strncpy(state->buffer.comment_block_start, word_str, sizeof(state->buffer.comment_block_start) - 1);
            continue;
        } else if (strcmp(type_str, "COMMENT_BLOCK_END") == 0) {
            strncpy(state->buffer.comment_block_end, word_str, sizeof(state->buffer.comment_block_end) - 1);
            continue;
        }

        state->buffer.num_syntax_rules++;
        state->buffer.syntax_rules = realloc(state->buffer.syntax_rules, sizeof(SyntaxRule) * state->buffer.num_syntax_rules);
        
        SyntaxRule *new_rule = &state->buffer.syntax_rules[state->buffer.num_syntax_rules - 1];
        new_rule->word = strdup(word_str);

        if (strcmp(type_str, "KEYWORD") == 0) {
            new_rule->type = SYNTAX_KEYWORD;
        } else if (strcmp(type_str, "TYPE") == 0) {
            new_rule->type = SYNTAX_TYPE;
        } else if (strcmp(type_str, "STD_FUNCTION") == 0) {
            new_rule->type = SYNTAX_STD_FUNCTION;
        } else {
            free(new_rule->word);
            state->buffer.num_syntax_rules--;
        }
    }
    fclose(file);
}

void get_pos_path(const char *filename, char *out_path, size_t size) {
    char config_dir[PATH_MAX];
    ensure_a2_config_dir(config_dir, sizeof(config_dir));
    
    char pos_dir[PATH_MAX];
    int sn = snprintf(pos_dir, sizeof(pos_dir), "%s/pos", config_dir);
    if (sn <= 0 || sn >= (int)sizeof(pos_dir)) return;
    mkdir(pos_dir, 0755);

    // Get absolute path to ensure uniqueness
    char abs_path[PATH_MAX];
    if (realpath(filename, abs_path) == NULL) {
        a2_strlcpy(abs_path, filename, sizeof(abs_path));
    }

    // Convert path to a safe filename (replace / with _)
    char safe_name[PATH_MAX];
    a2_strlcpy(safe_name, abs_path, sizeof(safe_name));
    
    for (int i = 0; safe_name[i]; i++) {
        if (safe_name[i] == '/') safe_name[i] = '_';
    }
    
    snprintf(out_path, size, "%s/%s.pos", pos_dir, safe_name);
}

void save_last_line(const char *filename, int line) {
    char pos_path[PATH_MAX];
    get_pos_path(filename, pos_path, sizeof(pos_path));
    
    debug_log("[POS] Saving last line %d to file %s\n", line, pos_path);
    FILE *f = fopen(pos_path, "w");
    if (f) {
        fprintf(f, "%d", line);
        fclose(f);
    } else {
        debug_log("[POS] FAILED to open %s for writing.\n", pos_path);
    }
}

int load_last_line(const char *filename) {
    char pos_path[PATH_MAX];
    get_pos_path(filename, pos_path, sizeof(pos_path));
    
    debug_log("[POS] Attempting to load last line from %s\n", pos_path);
    FILE *f = fopen(pos_path, "r");
    if (f) {
        int line = 0;
        if (fscanf(f, "%d", &line) == 1) {
            fclose(f);
            debug_log("[POS] Successfully loaded line %d from %s\n", line, pos_path);
            return line;
        }
        fclose(f);
        debug_log("[POS] Failed to read integer from %s\n", pos_path);
    } else {
        debug_log("[POS] Failed to open %s for reading.\n", pos_path);
    }
    return 0;
}

// ===================================================================
// 3. File Recovery
// ===================================================================

FileRecoveryChoice display_recovery_prompt(WINDOW *parent_win, EditorState *state) {
    int rows, cols;
    getmaxyx(parent_win, rows, cols);
    
    // Create a dialog window
    int win_height = 7;
    int win_width = 50;
    int start_y = (rows - win_height) / 2;
    int start_x = (cols - win_width) / 2;
    
    WINDOW *dialog_win = newwin(win_height, win_width, start_y, start_x);
    if (!dialog_win) {
        editor_set_status_msg(state, "Cannot display recovery prompt; file opening cancelled.");
        return RECOVER_ABORT;
    }
    keypad(dialog_win, TRUE);
    wbkgd(dialog_win, COLOR_PAIR(9));
    box(dialog_win, 0, 0);
    
    // Display message
    mvwprintw(dialog_win, 1, 2, "Recovery file found!");
    mvwprintw(dialog_win, 2, 2, "Choose an option:");
    mvwprintw(dialog_win, 3, 4, "(R)ecover from .sv");
    mvwprintw(dialog_win, 4, 4, "(O)pen original");
    mvwprintw(dialog_win, 5, 4, "(D)iff files");
    mvwprintw(dialog_win, 6, 4, "(I)gnore | (Q)uit");
    
    wrefresh(dialog_win);
    
    FileRecoveryChoice choice = RECOVER_ABORT;
    bool decided = false;
    
    while (!decided) {
        wint_t ch;
        wget_wch(dialog_win, &ch);
        ch = tolower(ch);
        
        switch (ch) {
            case 'r': choice = RECOVER_FROM_SV; decided = true; break;
            case 'o': choice = RECOVER_OPEN_ORIGINAL; decided = true; break;
            case 'd': choice = RECOVER_DIFF; decided = true; break;
            case 'i': choice = RECOVER_IGNORE; decided = true; break;
            case 'q': case 27: choice = RECOVER_ABORT; decided = true; break;
        }
    }
    
    delwin(dialog_win);
    return choice;
}

void handle_file_recovery(EditorState *state, const char *original_filename, const char *sv_filename) {
    WINDOW *win = ACTIVE_WS->windows[ACTIVE_WS->active_window_idx]->win;
    
    while (1) {
        FileRecoveryChoice choice = display_recovery_prompt(win, state);
        
        switch (choice) {
            case RECOVER_DIFF: {
                char diff_command[1024];
                snprintf(diff_command, sizeof(diff_command), "git diff --no-index -- %s %s", original_filename, sv_filename);
                run_and_display_command(diff_command, "--- DIFFERENCES ---");
                break; 
            }
            case RECOVER_FROM_SV:
                load_file_core(state, sv_filename);
                a2_strlcpy(state->buffer.filename, original_filename, sizeof(state->buffer.filename));
                state->buffer.modified = true;
                // Rebuild the save baseline from the original path, not the recovery file.
                free(state->buffer.shadow_copy);
                state->buffer.shadow_copy = NULL;
                state->buffer.last_mod_time = get_file_mod_time(original_filename);
                remove(sv_filename);
                editor_set_status_msg(state, "Recovered from %s. Save to confirm.", sv_filename);
                return;

            case RECOVER_OPEN_ORIGINAL:
                remove(sv_filename);
                load_file_core(state, original_filename);
                editor_set_status_msg(state, "Recovery file ignored and removed.");
                return;

            case RECOVER_IGNORE:
                load_file_core(state, original_filename);
                editor_set_status_msg(state, "Recovery file kept.");
                return;

            case RECOVER_ABORT:
                // Leave the current editor buffer untouched when opening is cancelled.
                editor_set_status_msg(state, "File opening cancelled.");
                return;
        }
    }
}

// Helper to get the path for the macros file
void get_macros_filename(char *buffer, size_t size) {
    char dir[PATH_MAX];
    ensure_a2_config_dir(dir, sizeof(dir));
    int sn = snprintf(buffer, size, "%s/macros.a2", dir);
    if (sn >= (int)size && size > 0) buffer[size - 1] = '\0';
}

void save_macros(EditorState *state) {
    char path[PATH_MAX];
    get_macros_filename(path, sizeof(path));

    FILE *f = fopen(path, "w");
    if (!f) {
        editor_set_status_msg(state, "Error saving macros: %s", strerror(errno));
        return;
    }

    for (int i = 0; i < 26; i++) {
        if (state->input.macro_registers[i]) {
            char reg = 'a' + i;
            char *content = state->input.macro_registers[i];
            fprintf(f, "%c:", reg);
            // Escape and write content
            for (size_t j = 0; j < strlen(content); j++) {
                char c = content[j];
                if (c == '\\') {
                    fputs("\\\\", f);
                } else if (c == '\n') {
                    fputs("\\n", f);
                } else if (!isprint(c)) {
                    fprintf(f, "\\x%02x", (unsigned char)c);
                } else {
                    fputc(c, f);
                }
            }
            fputc('\n', f);
        }
    }
    fclose(f);
    editor_set_status_msg(state, "Macros saved to %s", path);
}

void load_macros(EditorState *state) {
    char path[PATH_MAX];
    get_macros_filename(path, sizeof(path));
    FILE *f = fopen(path, "r");

    // 1. Try centralized path first
    if (!f) {
        // Fallback to old home directory file for backward compatibility during transition
        const char *home_dir = getenv("HOME");
        if (home_dir) {
            snprintf(path, sizeof(path), "%s/.a2_macros", home_dir);
            f = fopen(path, "r");
        }
    }

    // 2. If not found, try the current working directory (project root).
    if (!f) {
        snprintf(path, sizeof(path), ".a2_macros");
        f = fopen(path, "r");
    }

    // 3. If still not found, do nothing.
    if (!f) return;

    // Clear existing macros before loading
    for (int i = 0; i < 26; i++) {
        if (state->input.macro_registers[i]) {
            free(state->input.macro_registers[i]);
            state->input.macro_registers[i] = NULL;
        }
    }

    char line[MAX_LINE_LEN * 4]; // Allow for escaped content
    while (fgets(line, sizeof(line), f)) {
        char *trimmed_line = trim_whitespace(line);
        if (trimmed_line[0] == '#') {
            continue;
        }
        if (strlen(line) < 3 || line[1] != ':') continue; // Invalid line format

        int reg_idx = line[0] - 'a';
        if (reg_idx < 0 || reg_idx >= 26) continue; // Invalid register

        char *escaped_content = line + 2;
        // Trim newline
        escaped_content[strcspn(escaped_content, "\n")] = 0;

        char *unescaped = malloc(strlen(escaped_content) + 1);
        size_t unescaped_len = 0;
        for (size_t i = 0; i < strlen(escaped_content); ) {
            if (escaped_content[i] == '\\') {
                i++; // Move past the backslash
                if (i >= strlen(escaped_content)) break;
                
                if (escaped_content[i] == '\\') {
                    unescaped[unescaped_len++] = '\\';
                    i++;
                } else if (escaped_content[i] == 'n') {
                    unescaped[unescaped_len++] = '\n';
                    i++;
                } else if (escaped_content[i] == 'x') {
                    if (i + 2 < strlen(escaped_content)) {
                        char hex[3] = { escaped_content[i+1], escaped_content[i+2], '\0' };
                        unescaped[unescaped_len++] = (char)strtol(hex, NULL, 16);
                        i += 3;
                    } else { i++; }
                } else {
                    // Not a valid escape, just treat it literally
                    unescaped[unescaped_len++] = escaped_content[i];
                    i++;
                }
            } else {
                unescaped[unescaped_len++] = escaped_content[i];
                i++;
            }
        }
        unescaped[unescaped_len] = '\0';
        
        state->input.macro_registers[reg_idx] = strdup(unescaped);
        free(unescaped);
    }

    fclose(f);
    // No status message for automatic loading
}

void get_theme_config_path(char* buffer, size_t size) {
    const char *home_dir = getenv("HOME");
    if (home_dir) {
        snprintf(buffer, size, "%s/.a2_themedir", home_dir);
    } else {
        // Fallback if HOME is not set
        snprintf(buffer, size, ".a2_themedir");
    }
}

void get_default_theme_config_path(char *buffer, size_t size) {
    const char *home_dir = getenv("HOME");
    if (home_dir) {
        snprintf(buffer, size, "%s/.a2_default_theme", home_dir);
    } else {
        snprintf(buffer, size, ".a2_default_theme");
    }
}

void save_default_theme(const char * theme_name) {
    char path[PATH_MAX];
    get_default_theme_config_path(path, sizeof(path));
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "%s", theme_name);
        fclose(f);
    }
}

char *load_default_theme_name() {
    char path[PATH_MAX];
    get_default_theme_config_path(path, sizeof(path));
    FILE *f = fopen(path, "r"); // FIX: Open for reading
    if (!f) {
        return NULL; // File doesn't exist or can't be opened
    }
    
    char *theme_name = malloc(256);
    if (!theme_name) {
        fclose(f);
        return NULL;
    }

    // Try to read the theme name from the file
    if (fgets(theme_name, 256, f)) {
        theme_name[strcspn(theme_name, "\n")] = 0; // Remove newline
        fclose(f);
        // Ensure the line read was not empty
        if (theme_name[0] != '\0') {
            return theme_name;
        }
    } else {
        // If fgets fails (e.g., empty file), still need to close the handle
        fclose(f);
    }
    
    // Cleanup if theme name was empty or read failed
    free(theme_name);
    return NULL;
}

