#include "editor_debounce.h"

#include "defs.h"
#include "autocomplete_logic.h"
#include "command_execution.h"
#include "lsp_client.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static bool extract_markdown_image_path(const char *line, char *out_path, size_t out_size) {
    if (!line || !out_path || out_size == 0) return false;
    out_path[0] = '\0';

    const char *bang = strstr(line, "![");
    if (bang) {
        const char *bracket = strchr(bang, ']');
        if (bracket && *(bracket + 1) == '(') {
            const char *paren = strchr(bracket + 2, ')');
            if (paren) {
                size_t len = paren - (bracket + 2);
                if (len > 0 && len < out_size) {
                    strncpy(out_path, bracket + 2, len);
                    out_path[len] = '\0';
                    return true;
                }
            }
        }
    } else {
        const char *at = strstr(line, "@[");
        if (at) {
            const char *bracket = strchr(at + 2, ']');
            if (bracket) {
                size_t len = bracket - (at + 2);
                if (len > 0 && len < out_size) {
                    strncpy(out_path, at + 2, len);
                    out_path[len] = '\0';
                    return true;
                }
            }
        }
    }
    return false;
}

static void check_lsp_completion_debounce(EditorState *active_state) {
    if (!active_state->lsp.completion_pending) return;

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    long long elapsed_ns = (now.tv_sec - active_state->lsp.last_keystroke.tv_sec) * 1000000000LL;
    elapsed_ns += (now.tv_nsec - active_state->lsp.last_keystroke.tv_nsec);

    if (elapsed_ns > LSP_DEBOUNCE_NS) {
        active_state->lsp.completion_pending = false;
        editor_start_completion(active_state);
        if (active_state->input.word_to_complete[0] != '\0') {
            lsp_send_completion_request(active_state);
        }
    }
}

static void check_spell_hover_debounce(EditorState *active_state) {
    if (!active_state->spell.hover_pending || !active_state->spell.checker.enabled) return;

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    long long elapsed_ns = (now.tv_sec - active_state->spell.hover_last_move.tv_sec) * 1000000000LL;
    elapsed_ns += (now.tv_nsec - active_state->spell.hover_last_move.tv_nsec);

    if (elapsed_ns > 250000000LL) { // 250ms debounce
        active_state->spell.hover_pending = false;

        char word[100];
        get_word_at_cursor(active_state, word, sizeof(word));

        if (strlen(word) > 0 && !spell_checker_check_word(&active_state->spell.checker, word)) {
            if (strcmp(active_state->spell.hover_word, word) != 0) {
                int n_sugg = 0;
                char **suggestions = spell_checker_suggest(&active_state->spell.checker, word, &n_sugg);
                if (n_sugg > 0) {
                    char popup_msg[256] = "Did you mean: ";
                    for (int i = 0; i < n_sugg && i < 3; i++) {
                        strcat(popup_msg, suggestions[i]);
                        if (i < n_sugg - 1 && i < 2) strcat(popup_msg, ", ");
                    }
                    if (active_state->spell.hover_message) free(active_state->spell.hover_message);
                    active_state->spell.hover_message = strdup(popup_msg);
                    strcpy(active_state->spell.hover_word, word);
                    active_state->buffer.is_dirty = true;
                    spell_checker_free_suggestions(&active_state->spell.checker, suggestions, n_sugg);
                }
            }
        } else {
            if (active_state->spell.hover_message) {
                free(active_state->spell.hover_message);
                active_state->spell.hover_message = NULL;
                active_state->buffer.is_dirty = true;
            }
            active_state->spell.hover_word[0] = '\0';
        }
    }
}

static void check_image_hover_debounce(EditorState *active_state) {
    if (!active_state->image_hover.hover_pending || !global_config.image_preview_enabled) return;

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long long elapsed_ns = (now.tv_sec - active_state->image_hover.hover_last_move.tv_sec) * 1000000000LL;
    elapsed_ns += (now.tv_nsec - active_state->image_hover.hover_last_move.tv_nsec);

    if (elapsed_ns > 400000000LL) { // 400ms debounce
        active_state->image_hover.hover_pending = false;
        char *line = (active_state->cursor.line >= 0 && active_state->cursor.line < active_state->buffer.num_lines)
                     ? active_state->buffer.lines[active_state->cursor.line]
                     : NULL;
        char parsed_path[PATH_MAX] = {0};
        extract_markdown_image_path(line, parsed_path, sizeof(parsed_path));

        if (parsed_path[0] != '\0') {
            char final_path[PATH_MAX];
            if (parsed_path[0] != '/' && parsed_path[0] != '~') {
                char dir_path[PATH_MAX];
                a2_strlcpy(dir_path, active_state->buffer.filename, sizeof(dir_path));
                char *last_slash = strrchr(dir_path, '/');
                if (last_slash) {
                    *last_slash = '\0';
                    a2_path_join(final_path, sizeof(final_path), dir_path, parsed_path);
                } else {
                    a2_strlcpy(final_path, parsed_path, sizeof(final_path));
                }
            } else {
                a2_strlcpy(final_path, parsed_path, sizeof(final_path));
            }

            if (final_path[0] == '~') {
                char expanded[PATH_MAX];
                const char *home = getenv("HOME");
                if (home) {
                    snprintf(expanded, sizeof(expanded), "%.*s%.*s",
                             (int)(sizeof(expanded) / 2), home,
                             (int)(sizeof(expanded) / 2 - 1), final_path + 1);
                    a2_strlcpy(final_path, expanded, sizeof(final_path));
                }
            }

            if (strcmp(active_state->image_hover.image_path, final_path) != 0) {
                a2_strlcpy(active_state->image_hover.image_path, final_path, sizeof(active_state->image_hover.image_path));
                active_state->image_hover.kitty_image_id = 0;
            }
            active_state->buffer.is_dirty = true;
        } else {
            if (active_state->image_hover.image_path[0] != '\0') {
                active_state->image_hover.image_path[0] = '\0';
                active_state->buffer.is_dirty = true;
            }
        }
    }
}

static void process_active_editor_debouncers(void) {
    if (workspace_manager.num_workspaces <= 0 || ACTIVE_WS->num_windows <= 0) {
        return;
    }
    EditorWindow *active_jw = ACTIVE_WS->windows[ACTIVE_WS->active_window_idx];
    if (!active_jw || active_jw->type != WINDOW_TYPE_EDITOR || !active_jw->state) {
        return;
    }
    EditorState *state = active_jw->state;
    check_lsp_completion_debounce(state);
    check_spell_hover_debounce(state);
    check_image_hover_debounce(state);
}
