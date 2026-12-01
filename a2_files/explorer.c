#define _GNU_SOURCE
#include "window_management.h"
#include "explorer.h"
#include "fileio.h"
#include "themes.h"
#include "screen_ui.h"
#include "process_exec.h"
#include "cache.h"


#include <dirent.h>
#include <sys/stat.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <strings.h> // Para strcasecmp
#include <stdio.h>   // For snprintf in file operations
#include <libgen.h>  // For basename in status message
#include <ncurses.h>
#include <errno.h>
#include <limits.h>

// Forward declare for use in explorer
void run_and_display_command(char *const argv[], const char* title);


// Returns an icon based on filename and type (dir/file), respecting the configured mode
const char* get_explorer_icon(const char *filename, bool is_dir) {
    int mode = global_config.icon_mode;

    // Mode 0: ASCII (Minimalist)
    if (mode == 0) {
        return is_dir ? "/" : " ";
    }

    // Handle Directories
    if (is_dir) {
        if (mode == 2) return ""; // Nerd Font Folder
        return "📁";               // Emoji Folder
    }

    // Handle Files
    const char *ext = strrchr(filename, '.');
    
    // Nerd Font Mode (Mode 2)
    if (mode == 2) {
        if (!ext || ext == filename) {
            if (strcmp(filename, "Makefile") == 0) return "";
            return "󰈚";
        }
        if (strcmp(ext, ".c") == 0) return "";
        if (strcmp(ext, ".h") == 0) return "";
        if (strcmp(ext, ".cpp") == 0 || strcmp(ext, ".hpp") == 0 || strcmp(ext, ".cxx") == 0 || strcmp(ext, ".hxx") == 0) return "";
        if (strcmp(ext, ".py") == 0) return "";
        if (strcmp(ext, ".js") == 0 || strcmp(ext, ".jsx") == 0) return "";
        if (strcmp(ext, ".ts") == 0 || strcmp(ext, ".tsx") == 0) return "";
        if (strcmp(ext, ".go") == 0) return "";
        if (strcmp(ext, ".rs") == 0) return "";
        if (strcmp(ext, ".java") == 0) return "";
        if (strcmp(ext, ".sh") == 0) return "";
        if (strcmp(ext, ".html") == 0) return "";
        if (strcmp(ext, ".css") == 0 || strcmp(ext, ".scss") == 0) return "";
        if (strcmp(ext, ".json") == 0) return "";
        if (strcmp(ext, ".md") == 0) return "";
        if (strcmp(ext, ".git") == 0 || strcmp(ext, ".gitignore") == 0) return "";
        if (strcmp(ext, ".png") == 0 || strcmp(ext, ".jpg") == 0 || strcmp(ext, ".jpeg") == 0 || 
            strcmp(ext, ".gif") == 0 || strcmp(ext, ".svg") == 0 || strcmp(ext, ".ico") == 0) return "";
        if (strcmp(ext, ".zip") == 0 || strcmp(ext, ".rar") == 0 || strcmp(ext, ".tar") == 0 || 
            strcmp(ext, ".gz") == 0 || strcmp(ext, ".7z") == 0) return "";
        if (strcmp(ext, ".pdf") == 0) return "";
        return "󰈚";
    }

    // Emoji Mode (Mode 1 - Fallback/Default)
    if (!ext || ext == filename) {
        if (strcmp(filename, "Makefile") == 0) return "🛠️";
        return "📄";
    }

    if (strcmp(ext, ".s") == 0) return "🇦";
    if (strcmp(ext, ".c") == 0) return "🇨";
    if (strcmp(ext, ".h") == 0) return "🇭";
    if (strcmp(ext, ".py") == 0) return "🐍";
    if (strcmp(ext, ".js") == 0 || strcmp(ext, ".jsx") == 0) return "⚡";
    if (strcmp(ext, ".ts") == 0 || strcmp(ext, ".tsx") == 0) return "🇹";
    if (strcmp(ext, ".go") == 0) return "🐹";
    if (strcmp(ext, ".rs") == 0) return "🦀";
    if (strcmp(ext, ".java") == 0) return "☕";
    if (strcmp(ext, ".sh") == 0) return "❯_";
    if (strcmp(ext, ".html") == 0) return "🌐";
    if (strcmp(ext, ".css") == 0 || strcmp(ext, ".scss") == 0) return "🎨";
    if (strcmp(ext, ".json") == 0) return "{}";
    if (strcmp(ext, ".xml") == 0) return "<>";
    if (strcmp(ext, ".yml") == 0 || strcmp(ext, ".yaml") == 0) return "📋";
    if (strcmp(ext, ".toml") == 0) return "📋";
    if (strcmp(ext, ".env") == 0) return "🔒";
    if (strcmp(ext, ".md") == 0) return "📝";
    if (strcmp(ext, ".txt") == 0) return "📄";
    if (strcmp(ext, ".pdf") == 0) return "📚";
    if (strcmp(ext, ".png") == 0 || strcmp(ext, ".jpg") == 0 || strcmp(ext, ".jpeg") == 0 || 
        strcmp(ext, ".gif") == 0 || strcmp(ext, ".svg") == 0 || strcmp(ext, ".ico") == 0) return "🖼️";
    if (strcmp(ext, ".zip") == 0 || strcmp(ext, ".rar") == 0 || strcmp(ext, ".tar") == 0 || 
        strcmp(ext, ".gz") == 0) return "📦";
    if (strcmp(ext, ".git") == 0 || strcmp(ext, ".gitignore") == 0) return "🌿";

    return "📄";
}

void update_git_statuses(ExplorerState *state) {
    // clean last status
    if (state->git_status) {
        memset(state->git_status, ' ', state->num_entries);
    } else {
        return;
    }
    
    char *status_path = get_cache_filename("explorer_git_status.XXXXXX");
    if (!status_path) return;
    int fd = mkstemp(status_path);
    if (fd < 0) {
        free(status_path);
        return;
    }
    close(fd);
    char *const argv[] = {
        "git", "-C", state->current_path, "status", "--porcelain=v1", "-z", NULL
    };
    if (run_argv_to_file(argv, status_path, false) != 0) {
        remove(status_path);
        free(status_path);
        return;
    }
    FILE *fp = fopen(status_path, "r");
    remove(status_path);
    free(status_path);
    if (!fp) return;

    int first_status;
    while ((first_status = fgetc(fp)) != EOF) {
        int second_status = fgetc(fp);
        int separator = fgetc(fp);
        if (second_status == EOF || separator != ' ') break;
        char status[2] = {(char)first_status, (char)second_status};

        char path_buffer[PATH_MAX];
        size_t path_len = 0;
        bool path_fits = true;
        int ch;
        while ((ch = fgetc(fp)) != EOF && ch != '\0') {
            if (path_len + 1 < sizeof(path_buffer)) {
                path_buffer[path_len++] = (char)ch;
            } else {
                path_fits = false;
            }
        }
        if (ch == EOF) break;
        if (!path_fits) {
            if (status[0] == 'R' || status[0] == 'C' ||
                status[1] == 'R' || status[1] == 'C') {
                while ((ch = fgetc(fp)) != EOF && ch != '\0') {}
            }
            continue;
        }
        path_buffer[path_len] = '\0';
        char *filename = basename(path_buffer);

        for (int k = 0; k < state->num_entries; k++) {
            if (strcmp(state->entries[k], filename) == 0) {
                if (status[0] == '?' && status[1] == '?') state->git_status[k] = '?';
                else if (status[0] != ' ' && status[0] != '?') state->git_status[k] = '+';
                else if (status[1] != ' ') state->git_status[k] = '*';
                break;
            }
        }

        if (status[0] == 'R' || status[0] == 'C' ||
            status[1] == 'R' || status[1] == 'C') {
            while ((ch = fgetc(fp)) != EOF && ch != '\0') {}
            if (ch == EOF) break;
        }
    }
    fclose(fp);
}

// Variável global temporária para ser usada pelo qsort
static ExplorerState *qsort_state_ptr;

// Função de comparação para qsort
int compare_entries_qsort(const void *a, const void *b) {
    int idx_a = *(const int *)a;
    int idx_b = *(const int *)b;

    bool is_dir_a = qsort_state_ptr->is_dir[idx_a];
    bool is_dir_b = qsort_state_ptr->is_dir[idx_b];

    if (is_dir_a && !is_dir_b) return -1;
    if (!is_dir_a && is_dir_b) return 1;

    return strcasecmp(qsort_state_ptr->entries[idx_a], qsort_state_ptr->entries[idx_b]);
}

void free_explorer_state(ExplorerState *state) {
    if (!state) return;
    if (state->entries) {
        for (int i = 0; i < state->num_entries; i++) {
            free(state->entries[i]);
        }
        free(state->entries);
        free(state->is_dir);
        if (state->git_status) free(state->git_status);
        if (state->is_selected) free(state->is_selected); // Add this line
    }
    free(state);
}

void explorer_reload_entries(ExplorerState *state) {
    char *selected_name = NULL;
    if (state->entries && state->num_entries > 0 && state->selection < state->num_entries) {
        selected_name = strdup(state->entries[state->selection]);
    }

    if (state->entries) {
        for (int i = 0; i < state->num_entries; i++) {
            free(state->entries[i]);
        }
        free(state->entries);
        free(state->is_dir);
        if (state->git_status) free(state->git_status);
        if (state->is_selected) free(state->is_selected);
    }
    
    state->entries = NULL;
    state->is_dir = NULL;
    state->git_status = NULL; // reset pointers to null
    state->is_selected = NULL;
    state->num_entries = 0;
    state->num_selected = 0;

    DIR *d = opendir(state->current_path);
    if (!d) {
        if (selected_name) free(selected_name);
        return;
    }

    int temp_num_entries = 0;
    struct dirent *dir;
    while ((dir = readdir(d)) != NULL) {
        if (strcmp(dir->d_name, ".") == 0) continue;
        if (!state->show_hidden && dir->d_name[0] == '.') continue;
        if (state->is_filtering && strlen(state->filter_text) > 0) {
            if (strcasestr(dir->d_name, state->filter_text) == NULL) continue;
        }
        temp_num_entries++;
    }
    closedir(d);
    d = opendir(state->current_path);
    if (!d) {
        if (selected_name) free(selected_name);
        return;
    }

    state->entries = malloc(sizeof(char*) * temp_num_entries);
    state->is_dir = malloc(sizeof(bool) * temp_num_entries);
    state->git_status = malloc(sizeof(char) * temp_num_entries);
    state->is_selected = calloc(temp_num_entries, sizeof(bool));

    if (!state->entries || !state->is_dir || !state->git_status || !state->is_selected) {
        if (state->entries) { for(int i=0; i<state->num_entries; i++) free(state->entries[i]); free(state->entries); }
        if (state->is_dir) free(state->is_dir);
        if (state->git_status) free(state->git_status);
        if (state->is_selected) free(state->is_selected);
        state->entries = NULL; state->is_dir = NULL; state->git_status = NULL; state->is_selected = NULL;
        state->num_entries = 0;
        if (selected_name) free(selected_name);
        return;
    }

    state->num_entries = 0;
    while ((dir = readdir(d)) != NULL) {
        if (strcmp(dir->d_name, ".") == 0) continue;
        if (!state->show_hidden && dir->d_name[0] == '.') continue;
        if (state->is_filtering && strlen(state->filter_text) > 0) {
            if (strcasestr(dir->d_name, state->filter_text) == NULL) continue;
        }
        
        state->entries[state->num_entries] = strdup(dir->d_name);
        if (!state->entries[state->num_entries]) {
            for(int i=0; i<state->num_entries; i++) free(state->entries[i]);
            free(state->entries); free(state->is_dir); free(state->git_status); free(state->is_selected);
            state->entries = NULL; state->is_dir = NULL; state->git_status = NULL; state->is_selected = NULL;
            state->num_entries = 0;
            closedir(d);
            if (selected_name) free(selected_name);
            return;
        }

        char full_path[PATH_MAX];
        int sn270 = snprintf(full_path, sizeof(full_path), "%s/%s", state->current_path, dir->d_name);
        if (sn270 <= 0 || sn270 >= (int)sizeof(full_path)) { state->num_entries++; continue; }
        struct stat st;
        state->is_dir[state->num_entries] = (stat(full_path, &st) == 0 && S_ISDIR(st.st_mode));
        state->num_entries++;
    }
    closedir(d);

    if (state->num_entries > 0) {
        int *indices = malloc(state->num_entries * sizeof(int));
        if (!indices) { if (selected_name) free(selected_name); return; }
        for(int i=0; i<state->num_entries; i++) indices[i] = i;

        qsort_state_ptr = state;
        qsort(indices, state->num_entries, sizeof(int), compare_entries_qsort);
        qsort_state_ptr = NULL;

        char **sorted_entries = malloc(sizeof(char*) * state->num_entries);
        bool *sorted_is_dir = malloc(sizeof(bool) * state->num_entries);
        char *sorted_git_status = malloc(sizeof(char) * state->num_entries);
        bool *sorted_is_selected = calloc(state->num_entries, sizeof(bool));

        if (!sorted_entries || !sorted_is_dir || !sorted_git_status || !sorted_is_selected) {
            free(indices); free(sorted_entries); free(sorted_is_dir); free(sorted_git_status); free(sorted_is_selected);
            if (selected_name) free(selected_name);
            return;
        }

        for(int i=0; i<state->num_entries; i++) {
            sorted_entries[i] = state->entries[indices[i]];
            sorted_is_dir[i] = state->is_dir[indices[i]];
            if (state->git_status) sorted_git_status[i] = state->git_status[indices[i]];
            if (state->is_selected) sorted_is_selected[i] = state->is_selected[indices[i]];
        }

        free(state->entries);
        free(state->is_dir);
        free(state->git_status);
        free(state->is_selected);

        state->entries = sorted_entries;
        state->is_dir = sorted_is_dir;
        state->git_status = sorted_git_status;
        state->is_selected = sorted_is_selected;
        
        free(indices);
        
        memset(state->git_status, ' ', state->num_entries);
        update_git_statuses(state);

        if (selected_name) {
            bool found = false;
            for (int i = 0; i < state->num_entries; i++) {
                if (strcmp(state->entries[i], selected_name) == 0) {
                    state->selection = i;
                    found = true;
                    break;
                }
            }
            if (!found) {
                if (state->selection >= state->num_entries) {
                    state->selection = state->num_entries > 0 ? state->num_entries - 1 : 0;
                }
            }
        } else {
             state->selection = 0;
        }
        
        if (state->selection < state->scroll_top) {
            state->scroll_top = state->selection;
        } else if (state->num_entries > 0 && state->selection >= state->scroll_top + 10) {
            state->scroll_top = state->selection - 5;
            if (state->scroll_top < 0) state->scroll_top = 0;
        }

    } else {
        state->selection = 0;
        state->scroll_top = 0;
    }
    
    if (selected_name) free(selected_name);
}


void draw_file_preview(WINDOW *win, const char *filepath, int start_y, int start_x, int height, int width) {
    // clean the space for the preview
    for (int i = 0; i < height; i++) {
        mvwprintw(win, start_y, start_x, "%*s", width, " ");
    }
    
    // draw the vertical border to divide
    for (int i = 0; i < height; i++) {
        mvwaddch(win, start_y + i, start_x - 1, ACS_VLINE);
    }
    
    struct stat st;
    
    if (stat(filepath, &st) != 0 || S_ISDIR(st.st_mode)) {
        return; // we don't show the preview of a file or folder that is invalid
    }
    
    FILE *f = fopen(filepath, "r");
    if (!f) {
        mvwprintw(win, start_y, start_x + 1, "Unable to read file.");
        return;
    }
    
    char line[1024];
    int line_idx = 0;
    
    // make the color dim/grey for the preview to differentiate from the editro
    wattron(win, COLOR_PAIR(8) | A_DIM);
    
    while (fgets(line, sizeof(line), f) && line_idx < height) {
        // remove the end of line for exibition
        line[strcspn(line, "\n")] = 0;
        line[strcspn(line, "\r")] = 0;
        
        // truncate the line if its wider then the preview
        if ((int)strlen(line) > width - 2) {
            line[width - 2] = '\0';
        }
        
        mvwprintw(win, start_y + line_idx, start_x + 1, "%s", line);
        line_idx++;
    }
    wattroff(win, A_DIM);
    fclose(f);
}

void explorer_redraw(EditorWindow *jw) {
    ExplorerState *state = jw->explorer_state;
    werase(jw->win);
    box(jw->win, 0, 0);
    
    if (state->is_filtering) {
        mvwprintw(jw->win, 0, 2, " Filter: [%s_] ", state->filter_text);
    } else if (strlen(state->filter_text) > 0) {
        mvwprintw(jw->win, 0, 2, " Filtered: \"%s\" (Press '/' to change) ", state->filter_text);
    } else {
        char display_path[jw->width - 4];
        snprintf(display_path, sizeof(display_path), " %s ", state->current_path);
        mvwprintw(jw->win, 0, 2, "%.*s", jw->width - 4, display_path);
    }
    
    
    int list_width = jw->width - 2; // default width, without preview
    
    // only activates if there space
    if (state->show_preview && jw->width > 40) {
        list_width = (jw->width / 2) - 1;
    }
    
    int viewable_lines = jw->height - 3; // Make space for status line

    for (int i = 0; i < viewable_lines; i++) {
        int entry_idx = state->scroll_top + i;
        if (entry_idx >= state->num_entries) break;

        if (entry_idx == state->selection) wattron(jw->win, A_REVERSE);
        
        const char* icon = get_explorer_icon(state->entries[entry_idx], state->is_dir[entry_idx]);
        
        char git_char = ' '; // Inicializa com espaço
        if (state->git_status) { // Proteção contra NULL
            git_char = state->git_status[entry_idx];
        }
        
        int color = 0;
        if (git_char == '+') color = 4;       // Green, staged
        else if (git_char == '*') color = 3;  // Yellow, modified
        else if (git_char == '?') color = 11; // Red, untracked
        
        if (color) wattron(jw->win, COLOR_PAIR(color));
        
        if (git_char != ' ') {
             mvwprintw(jw->win, i + 1, 2, "%c %s %s", git_char, icon, state->entries[entry_idx]);
        } else {
             mvwprintw(jw->win, i + 1, 2, "  %s %s", icon, state->entries[entry_idx]);
        }
        
        if (color) wattroff(jw->win, COLOR_PAIR(color));
        
        if (entry_idx == state->selection) wattroff(jw->win, A_REVERSE);
        
        char entry_name[256];
        snprintf(entry_name, sizeof(entry_name), "%.*s", list_width - 5, state->entries[entry_idx]);
        
        if (state->show_preview && jw->width > 40 && state->num_entries > 0) {
            char full_path[PATH_MAX];
            a2_path_join(full_path, sizeof(full_path), state->current_path, state->entries[state->selection]);
            
            draw_file_preview(jw->win, full_path, 1, list_width + 1, jw->height - 2, jw->width - list_width - 2);
        }
        
        bool is_marked = false; // Inicializa com false
        if (state->is_selected) { // Proteção contra NULL
            is_marked = state->is_selected[entry_idx];
        }
        
        if (is_marked) {
            wattron(jw->win, COLOR_PAIR(PAIR_WARNING)); // uses yellow or any other color to highlight
            mvwprintw(jw->win, i + 1, 1, ">"); // visual mark in the border
        } else {
            mvwaddch(jw->win, i + 1, 1, ' ');
        }
    }
    const char *msg_to_show = NULL;
    if (state->status_msg[0] != '\0') {
        msg_to_show = state->status_msg;
    } else if (state->clipboard_operation != OP_NONE) {
        static char clipboard_msg[PATH_MAX + 20];
        (void)clipboard_msg;
        
        // char *filename = basename(state->source_path);
        // snprintf(clipboard_msg, sizeof(clipboard_msg), "[%s : %s]", op_str, filename);
        
        msg_to_show = clipboard_msg;
    }
    
    if (msg_to_show) {
        wattron(jw->win, A_REVERSE);
        for (int i = 1; i < jw->width - 1; i++) {
            mvwaddch(jw->win, jw->height - 2, i, ' ');
        }
        mvwprintw(jw->win, jw->height - 2, 2, "%.*s", jw->width - 4, msg_to_show);
        wattroff(jw->win, A_REVERSE);
    }
    // clena the message status after using it one time
    if (state->status_msg[0] != '\0') {
        state->status_msg[0] =  '\0';
    }
    wnoutrefresh(jw->win);
    state->is_dirty = false;
}

void explorer_process_input(EditorWindow *jw, wint_t ch, bool *should_exit) {
    ExplorerState *state = jw->explorer_state;
    state->is_dirty = true;
    int viewable_lines = jw->height - 2;
    char selected_path[PATH_MAX];

    if (state->num_entries > 0 && state->selection < state->num_entries) {
        a2_path_join(selected_path, sizeof(selected_path), state->current_path, state->entries[state->selection]);
    }

    // Handle Alt key sequences for global shortcuts
    if (ch == 27) { // ESC
        nodelay(jw->win, TRUE);
        int next_ch = wgetch(jw->win);
        nodelay(jw->win, FALSE);

        if (next_ch != ERR) { // This is an Alt sequence
            if (next_ch == 'x' || next_ch == 'X') {
                close_active_window(should_exit);
                return;
            }
            if (next_ch == 'n') {
                cycle_workspaces(-1);
                return;
            }
            if (next_ch == 'm') {
                cycle_workspaces(1);
                return;
            }
             if (next_ch == '.' || next_ch == '>') {
                cycle_layout();
                return;
            }
            // If not a recognized global shortcut, ignore for now.
            return;
        }
        // If it was just a plain ESC, fall through to do nothing.
    }

    if (state->is_filtering) {
        if (ch == 27 || ch == '\n' || ch == '\r') {
            state->is_filtering = false;
        } else if (ch == KEY_BACKSPACE || ch == 127 || ch == '\b') {
            int len = strlen(state->filter_text);
            if (len > 0) {
                state->filter_text[len - 1] = '\0';
                explorer_reload_entries(state);
            }
        } else if (ch >= 32 && ch <= 126 && strlen(state->filter_text) < 255) {
            int len = strlen(state->filter_text);
            state->filter_text[len] = (char)ch;
            state->filter_text[len + 1] = '\0';
            explorer_reload_entries(state);
        }
        if (state->selection >= state->num_entries) {
            state->selection = state->num_entries > 0 ? state->num_entries - 1 : 0;
        }
        return;
    }

    switch(ch) {
        case '/':
            state->is_filtering = true;
            memset(state->filter_text, 0, sizeof(state->filter_text));
            break;
        case 27: // clean selection, if theres one or acts like navigation shortcut
            if (state->num_selected > 0) {
                memset(state->is_selected, 0, state->num_entries * sizeof(bool));
                state->num_selected = 0;
                state->is_dirty = true;
                return; // return to not close the windown
            } else {
                previous_window();
            }
            break;
        case ' ': // toggle selection
            if (state->num_entries > 0) {
                state->is_selected[state->selection] = !state->is_selected[state->selection];
                
                // update the counter                
                if (state->is_selected[state->selection]) state->num_selected++;
                else state->num_selected--;
                
                // move the cursor automatically down, improve the flux                
                if (state->selection < state->num_entries -1) state->selection++;
            }
            break;
        case 'a':     // git add
            if (state->num_entries > 0) {
                run_cmd("git", "add", selected_path, NULL);
                explorer_reload_entries(state);
            }
            break;
        case 'u':     // git unstage
            if (state->num_entries > 0) {
                run_cmd("git", "restore", "--staged", selected_path, NULL);
                explorer_reload_entries(state);
            }
            break;
        case '.':
        case 'h':
            state->show_hidden = !state->show_hidden;
            explorer_reload_entries(state);
            break;
            
        case 'D': // shift d, diff selected files
            if (state->num_selected == 2) {
                // case 1: diff between the 2 selected files
                char *file1 = NULL, *file2 = NULL;
                
                // find the 2 files
                for (int i = 0; i < state->num_entries; i++) {
                    if (state->is_selected[i]) {
                        if (!file1) file1 = state->entries[i];
                        else file2 = state->entries[i];
                    }
                }
                
                if (file1 && file2) {
                    char file1_path[PATH_MAX], file2_path[PATH_MAX];
                    a2_path_join(file1_path, sizeof(file1_path), state->current_path, file1);
                    a2_path_join(file2_path, sizeof(file2_path), state->current_path, file2);
                    // --no-index allows diffing files not tracked by git.
                    char *const argv[] = {"git", "diff", "--no-index", "--", file1_path, file2_path, NULL};
                    run_and_display_command(argv, "Diff selected files");
                }
            }
            
            else if (state->num_entries > 0 && !state->is_dir[state->selection]) {
                    // "git diff HEAD -- file"  mostra what have changed in the last commit
                    char *const argv[] = {"git", "diff", "HEAD", "--", selected_path, NULL};
                    run_and_display_command(argv, "File Diff");
            }
            break;
        case 'C':     // commit
            {
                char msg[256];
                bool has_input = ui_ask_input("Commit Message (Enter for full editor)", msg, 256);
                
                // cenary 3: empty message -> open full editro
                
                if (!has_input || strlen(msg) == 0) {
                    char *const cmd[] = {"git", "commit", NULL};
                    create_generic_terminal_window(cmd);
                    explorer_reload_entries(state);
                    // update after closing the terminal
                }
                
                // cenary 2: message too long (> 70 chars)
                else if (strlen(msg) > 70) {
                    if (ui_confirm("Message too long (>70). Open full editor?")) {
                        char *const cmd[] = {"git", "commit", NULL};
                        create_generic_terminal_window(cmd);
                        
                    } else {
                        char *const argv[] = {"git", "commit", "-m", msg, NULL};
                        run_and_display_command(argv, "Git Commit Result");
                    }
                    explorer_reload_entries(state);
                }
                // cenary 1: normal message
                else {
                    char *const argv[] = {"git", "commit", "-m", msg, NULL};
                    run_and_display_command(argv, "Git Commit Result");
                    explorer_reload_entries(state);
                }
            }
            break;
        case 'p':
            {
                char *const argv[] = {"git", "push", NULL};
                run_and_display_command(argv, "Git Push Result");
            }
            break;
        case 'P':
            state->show_preview = !state->show_preview;
            state->is_dirty = true;
            break;
        case 'x': // batch cut
           if (state->clipboard_paths) {
               for(int i = 0; i < state->num_clipboard_items; i++) free(state->clipboard_paths[i]);
               free(state->clipboard_paths);
               state->clipboard_paths = NULL;
           }
           state->num_clipboard_items = 0;
           
           if (state->num_selected > 0) {
               state->clipboard_paths = malloc(sizeof(char*) * state->num_selected);
               for (int i = 0; i < state->num_entries; i++) {
                   if (state->is_selected[i]) {
                       char full_path[PATH_MAX];
                       a2_path_join(full_path, sizeof(full_path), state->current_path, state->entries[i]);
                       state->clipboard_paths[state->num_clipboard_items++] = strdup(full_path);
                   }
               }
           } else if (state->num_entries > 0) {
               state->clipboard_paths = malloc(sizeof(char*) * 1);
               char full_path[PATH_MAX];
               a2_path_join(full_path, sizeof(full_path), state->current_path, state->entries[state->selection]);
               state->clipboard_paths[0] = strdup(full_path);
               state->num_clipboard_items = 1;
           }
           
           state->clipboard_operation = OP_CUT;
           snprintf(state->status_msg, sizeof(state->status_msg), "Cut %d items.", state->num_clipboard_items);
           memset(state->is_selected, 0, state->num_entries * sizeof(bool));
           state->num_selected = 0;
           state->is_dirty = true;
           break;
        case 'q':
            close_active_window(should_exit);
            break;
        case KEY_CTRL_RIGHT_BRACKET:
            next_window();
            break;
        case KEY_UP:
        case 'k':
            if (state->selection > 0) state->selection--;
            if (state->selection < state->scroll_top) state->scroll_top = state->selection;
            state->is_dirty = true;
            break;
        case KEY_DOWN:
        case 'j':
            if (state->selection < state->num_entries - 1) state->selection++;
            if (state->selection >= state->scroll_top + viewable_lines) state->scroll_top = state->selection - viewable_lines + 1;
            state->is_dirty = true;
            break;
       case 'c': // batch copy
           // clean the old clipboard
           if (state->clipboard_paths) {
               for(int i = 0; i < state->num_clipboard_items; i++) {
                   free(state->clipboard_paths[i]);
                   free(state->clipboard_paths);
                   state->clipboard_paths = NULL;
               }
               state->num_clipboard_items = 0;
               
               // verify if it's a multiple selection, if not, uses what's below the cursor
               if (state->num_selected > 0) {
                   state->clipboard_paths = malloc(sizeof(char*) *state->num_selected);
                   for (int i = 0; i < state->num_entries; i++) {
                       if (state->is_selected[i]) {
                           char full_path[PATH_MAX];
                           a2_path_join(full_path, sizeof(full_path), state->current_path, state->entries[i]);
                           state->clipboard_paths[state->num_clipboard_items++] = strdup(full_path);
                       }
                   }
               } else if (state->num_entries > 0) {
                   // copy only the current item
                   state->clipboard_paths = malloc(sizeof(char*) * 1);
                   char full_path[PATH_MAX];
                   a2_path_join(full_path, sizeof(full_path), state->current_path, state->entries[state->selection]);
                   state->clipboard_paths[0] = strdup(full_path);
                   state->num_clipboard_items = 1;
           }
           
           state->clipboard_operation = OP_COPY;
           snprintf(state->status_msg, sizeof(state->status_msg), "Copied %d items.", state->num_clipboard_items);
           }           
           // clean the visual selection after copying
           memset(state->is_selected, 0, state->num_entries * sizeof(bool));
           state->num_selected = 0;
           state->is_dirty = true;
           break;
           
         case 'v': // batch paste
             if (state->clipboard_operation != OP_NONE && state->num_clipboard_items > 0) {
                 
                 // iterate over all items in clipboard
                 for (int i = 0 ; i < state->num_clipboard_items; i++) {
                     if (state->clipboard_operation == OP_COPY) {
                         run_cmd("cp", "-r", state->clipboard_paths[i], state->current_path, NULL);
                     } else {
                         run_cmd("mv", state->clipboard_paths[i], state->current_path, NULL);
                     }
                 }
                 
                 snprintf(state->status_msg, sizeof(state->status_msg), "Pasted %d items.", state->num_clipboard_items);
                 
                 if (state->clipboard_operation == OP_CUT) {
                     // if cutting, clean the keyboard after paste
                     for (int i = 0; i < state->num_clipboard_items; i++) {
                         free(state->clipboard_paths);
                         state->clipboard_paths = NULL;
                         state->num_clipboard_items = 0;
                         state->clipboard_operation = OP_NONE;
                     }
                     explorer_reload_entries(state);
                 }
                 break;
        case 'd': // batch delete
            if (state->num_entries > 0) {
                int items_to_delete = (state->num_selected > 0) ? state->num_selected : 1;
                char prompt[100];
                snprintf(prompt, sizeof(prompt), "Delete %d item(s)?", items_to_delete);
                
                if(ui_confirm(prompt)) {
                    if (state->num_selected > 0) {
                        // delete all the selected files
                        for (int i = 0; i < state->num_entries; i++) {
                            if (state->is_selected[i]) {
                                char full_path[PATH_MAX];
                                a2_path_join(full_path, sizeof(full_path), state->current_path, state->entries[i]);
                                run_cmd("rm", "-rf", full_path, NULL);
                            }
                        }
                        // clean selection
                        memset(state->is_selected, 0, state->num_entries * sizeof(bool));
                        state->num_selected = 0;
                    } else {
                        char full_path[PATH_MAX];
                        a2_path_join(full_path, sizeof(full_path), state->current_path, state->entries[state->selection]);
                        run_cmd("rm", "-rf", full_path, NULL);
                }
                explorer_reload_entries(state);
            }
                
        }
        state->is_dirty = true;
        break;

        case 'r':  // Rename
            if (state->num_entries > 0) {
                char new_name[256];
                if (ui_ask_input("Rename to", new_name, 256)) {
                    char new_path[PATH_MAX];
                    a2_path_join(new_path, sizeof(new_path), state->current_path, new_name);
                    
                    if (rename(selected_path, new_path) == 0) {
                        snprintf(state->status_msg, sizeof(state->status_msg), "Renamed to %.*s", (int)(sizeof(state->status_msg) - 15), new_name);
                        explorer_reload_entries(state);
                    } else {
                        snprintf(state->status_msg, sizeof(state->status_msg), "Error renaming: %s", strerror(errno));
                    }
                }
            }
            state->is_dirty = true;
            break;
        case 'n': // New file
            {
                char file_name[256];
                if (ui_ask_input("New file name", file_name, 256)) {
                    char new_file_path[PATH_MAX];
                    a2_path_join(new_file_path, sizeof(new_file_path), state->current_path, file_name);
                    FILE *f = fopen(new_file_path, "w");
                    if (f) {
                        fclose(f);
                        snprintf(state->status_msg, sizeof(state->status_msg), "File '%.*s' created.", (int)(sizeof(state->status_msg) - 20), file_name);
                        explorer_reload_entries(state);
                    } else {
                        snprintf(state->status_msg, sizeof(state->status_msg), "Error creating the file: %s", strerror(errno));
                    }
                }
            }
            state->is_dirty = true;
            break;
        case 'N': // New directory
            {
                char dir_name[256];
                if (ui_ask_input("New directory name", dir_name, 256)) {
                    char new_dir_path[PATH_MAX];
                    a2_path_join(new_dir_path, sizeof(new_dir_path), state->current_path, dir_name);
                    if (mkdir(new_dir_path, 0755) == 0) {
                        snprintf(state->status_msg, sizeof(state->status_msg), "Directory '%.*s' created.", (int)(sizeof(state->status_msg) - 25), dir_name);
                        explorer_reload_entries(state);
                    } else {
                        snprintf(state->status_msg, sizeof(state->status_msg), "Error creating the directory: %s", strerror(errno));
                        }
                }
            }
            break;
        case 'b': // git blame
            if (state->num_entries > 0 && !state->is_dir[state->selection]) {
                char *const argv[] = {"git", "blame", "--", selected_path, NULL};
                run_and_display_command(argv, "Git Blame");
            }
            break;
        case 'X': // execute
            if (state->num_entries > 0 && !state->is_dir[state->selection]) {
            // verify if the files is a executable
            if (access(selected_path, X_OK) == 0) {
                char cmd[PATH_MAX + 50];
                snprintf(cmd, sizeof(cmd), "\"%s\"", selected_path);
                // run the command in the integrated terminal
                execute_command_in_terminal(cmd);
            } else {
                snprintf(state->status_msg, sizeof(state->status_msg), "File is not a executable.");
            }
        }
        break;
        case KEY_ENTER:
        case '\n':
            if (state->num_entries == 0) break;

            if (state->is_dir[state->selection]) {
                if (strcmp(state->entries[state->selection], "..") == 0) {
                    char *last_slash = strrchr(state->current_path, '/');
                    if (last_slash != NULL && last_slash != state->current_path) {
                        *last_slash = '\0';
                    } else if (last_slash == state->current_path && strlen(state->current_path) > 1) {
                        *(last_slash + 1) = '\0';
                    }
                } else {
                    char resolved_path[PATH_MAX];
                    if (realpath(selected_path, resolved_path)) {
                        a2_strlcpy(state->current_path, resolved_path, sizeof(state->current_path));
                    } else {
                        snprintf(state->status_msg, sizeof(state->status_msg),
                                 "Cannot resolve directory: %s", strerror(errno));
                        break;
                    }
                }
                explorer_reload_entries(state);
            } else {
                // Open file logic
                mvwprintw(jw->win, jw->height - 1, 2, "Open in window [1-9]: ");
                wrefresh(jw->win);
                wint_t target_ch;
                wget_wch(jw->win, &target_ch);
                if (target_ch >= '1' && target_ch <= '9') {
                    int target_idx = target_ch - '1';
                    if (target_idx < ACTIVE_WS->num_windows && ACTIVE_WS->windows[target_idx]->type == WINDOW_TYPE_EDITOR) {
                        load_file(ACTIVE_WS->windows[target_idx]->state, selected_path);
                        ACTIVE_WS->active_window_idx = target_idx;
                    }
                }
            }
            break;
    }
}
}
