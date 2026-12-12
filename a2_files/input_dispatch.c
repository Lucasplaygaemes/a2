#include "defs.h"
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

static bool handle_lsp_code_action_input(EditorState *state, wint_t ch) {
    if (!state->lsp.code_action_popup_visible) return false;
    switch ((int)ch) {
        case 'j':
        case KEY_DOWN:
            if (state->lsp.code_action_selected < state->lsp.code_actions_count - 1)
                state->lsp.code_action_selected++;
            break;
        case 'k':
        case KEY_UP:
            if (state->lsp.code_action_selected > 0)
                state->lsp.code_action_selected--;
            break;
        case '\n':
        case '\r':
        case KEY_ENTER:
            lsp_apply_code_action(state, state->lsp.code_action_selected);
            break;
        case 27: /* Esc */
            lsp_free_code_actions(state);
            editor_set_status_msg(state, "Code action cancelled.");
            break;
        default:
            break;
    }
    state->buffer.is_dirty = true;
    return true;
}

static bool handle_movable_popup_input(EditorState *state, wint_t ch) {
    if (!state->lsp.is_popup_movable) return false;
    switch (ch) {
        case KEY_UP:    state->lsp.popup_y--; break;
        case KEY_DOWN:  state->lsp.popup_y++; break;
        case KEY_LEFT:  state->lsp.popup_x--; break;
        case KEY_RIGHT: state->lsp.popup_x++; break;
        case KEY_MOUSE: {
            MEVENT event;
            if (getmouse(&event) == OK) {
                if (event.bstate & BUTTON1_CLICKED || event.bstate & BUTTON1_PRESSED) {
                    state->lsp.popup_y = event.y - (state->lsp.popup_height / 2);
                    state->lsp.popup_x = event.x - (state->lsp.popup_width / 2);
                }
            }
            break;
        }
        case '\n':
        case '\r':
        case KEY_ENTER:
            state->lsp.is_popup_pinned = true;
            state->lsp.is_popup_movable = false;
            break;
        case 27: // ESC
            state->lsp.is_popup_movable = false;
            state->lsp.is_popup_pinned = false;
            if (state->lsp.diagnostic_popup) {
                delwin(state->lsp.diagnostic_popup);
                state->lsp.diagnostic_popup = NULL;
            }
            state->lsp.is_popup_visible = false;
            if (state->spell.hover_message) {
                free(state->spell.hover_message);
                state->spell.hover_message = NULL;
            }
            break;
    }

    if (state->lsp.popup_y < 0) state->lsp.popup_y = 0;
    if (state->lsp.popup_x < 0) state->lsp.popup_x = 0;

    state->buffer.is_dirty = true;
    return true;
}

static bool check_and_consume_kitty_apc(WINDOW *win, wint_t ch) {
    if (ch != 27 || !win) return false;
    nodelay(win, TRUE);
    wint_t next_ch;
    int get_result = wget_wch(win, &next_ch);
    nodelay(win, FALSE);

    if (get_result != ERR && next_ch == '_') {
        wtimeout(win, 500);
        wint_t apc_ch;
        int esc_seen = 0;
        while (wget_wch(win, &apc_ch) != ERR) {
            if (apc_ch == 27) esc_seen = 1;
            else if (esc_seen && apc_ch == '\\') break;
            else esc_seen = 0;
        }
        wtimeout(win, -1);
        return true;
    } else if (get_result != ERR) {
        unget_wch(next_ch);
    }
    return false;
}

static void append_macro_char(EditorState *state, wint_t ch) {
    int reg_idx = state->input.recording_register_idx;
    char new_chars[MB_CUR_MAX + 1];
    int len = wctomb(new_chars, ch);
    if (len > 0) {
        new_chars[len] = '\0';
        char *old_macro = state->input.macro_registers[reg_idx];
        if (old_macro == NULL) {
            state->input.macro_registers[reg_idx] = strdup(new_chars);
        } else {
            char *new_macro = malloc(strlen(old_macro) + len + 1);
            strcpy(new_macro, old_macro);
            strcat(new_macro, new_chars);
            free(old_macro);
            state->input.macro_registers[reg_idx] = new_macro;
        }
    }
}

static bool handle_completion_mode_input(EditorState *state, wint_t ch, WINDOW *active_win) {
    if (state->input.completion_mode == COMPLETION_NONE) return false;
    int win_h = 0;
    if (state->input.completion_win) win_h = getmaxy(state->input.completion_win);

    switch (ch) {
        case KEY_UP:
            state->input.selected_suggestion--;
            if (state->input.selected_suggestion < 0) {
                state->input.selected_suggestion = state->input.num_suggestions - 1;
                if (win_h > 0) {
                    int new_top = state->input.num_suggestions - win_h;
                    state->input.completion_scroll_top = new_top > 0 ? new_top : 0;
                }
            }
            if (state->input.selected_suggestion < state->input.completion_scroll_top) {
                state->input.completion_scroll_top = state->input.selected_suggestion;
            }
            return true;
        case ' ':
        case KEY_DOWN:
            state->input.selected_suggestion++;
            if (state->input.selected_suggestion >= state->input.num_suggestions) {
                state->input.selected_suggestion = 0;
                state->input.completion_scroll_top = 0;
            }
            if (win_h > 0 && state->input.selected_suggestion >= state->input.completion_scroll_top + win_h) {
                state->input.completion_scroll_top = state->input.selected_suggestion - win_h + 1;
            }
            return true;
        case KEY_ENTER: case '\n': case 13:
            editor_apply_completion(state);
            return true;
        case 27: // ESC or Alt
            if (active_win) {
                nodelay(active_win, TRUE);
                wint_t completion_next_ch;
                int completion_get_result = wget_wch(active_win, &completion_next_ch);
                nodelay(active_win, FALSE);

                if (completion_get_result != ERR && (completion_next_ch == 's' || completion_next_ch == 'S')) {
                    editor_expand_snippet(state);
                    return true;
                }
            }
            editor_end_completion(state);
            return true;
        default:
            editor_end_completion(state);
            return false;
    }
}

static void handle_operator_pending_mode(EditorState *state, wint_t ch, bool *should_exit) {
    char op = state->input.pending_operator;

    // Se já estivermos no modo objeto de texto esperando a tecla alvo (ex: 'w' em 'diw')
    if (state->input.pending_text_object_mode != 0) {
        char inner_mode = state->input.pending_text_object_mode;
        state->input.pending_text_object_mode = 0;
        state->input.pending_operator = 0;
        state->input.mode = NORMAL;

        int sl, sc, el, ec;
        bool inner = (inner_mode == 'i');
        if (find_text_object_bounds(state, ch, inner, &sl, &sc, &el, &ec)) {
            state->cursor.selection_start_line = sl;
            state->cursor.selection_start_col = sc;
            state->cursor.line = el;
            state->cursor.col = ec;

            if (op == 'd') {
                editor_delete_selection(state);
            } else if (op == 'y') {
                editor_yank_selection(state);
                state->cursor.visual_selection_mode = VISUAL_MODE_NONE;
            } else if (op == 'c') {
                editor_delete_selection(state);
                state->input.mode = INSERT;
            } else if (op == '>' || op == '<') {
                push_undo(state); clear_redo_stack(state);
                for (int i = sl; i <= el; i++) {
                    if (op == '>') editor_ident_line(state, i);
                    else           editor_unindent_line(state, i);
                }
                state->cursor.line = sl; state->cursor.col = 0;
                state->cursor.ideal_col = 0; state->buffer.is_dirty = true;
            }
        } else {
            editor_set_status_msg(state, "Objeto de texto nao encontrado.");
        }
    }
    // Se o usuário digitou 'i' ou 'a' para selecionar um objeto de texto
    else if (ch == 'i' || ch == 'a') {
        state->input.pending_text_object_mode = ch;
        editor_set_status_msg(state, "-- (%c) %c --", op, (char)ch);
    }
    // Execução padrão: duplicação de operador (dd, yy, cc) ou operador + movimento
    else {
        int count = state->input.prefix_count > 0 ? state->input.prefix_count : 1;
        state->input.prefix_count = 0;
        state->input.pending_operator = 0;
        state->input.mode = NORMAL;

        if (ch == (wint_t)op) { // dd, yy ou cc — repete N vezes
            if (op == 'd') {
                for (int i = 0; i < count; i++) editor_delete_line(state);
            } else if (op == 'y') {
                // Para yy com count, selecionamos N linhas e yankamos
                state->cursor.selection_start_line = state->cursor.line;
                state->cursor.selection_start_col = 0;
                int end = state->cursor.line + count - 1;
                if (end >= state->buffer.num_lines) end = state->buffer.num_lines - 1;
                state->cursor.line = end;
                state->cursor.col = state->buffer.lines[end] ? (int)strlen(state->buffer.lines[end]) : 0;
                state->cursor.visual_selection_mode = VISUAL_MODE_LINE;
                editor_yank_selection(state);
                state->cursor.visual_selection_mode = VISUAL_MODE_NONE;
                state->cursor.line = state->cursor.selection_start_line;
                state->cursor.col = 0;
            } else if (op == 'c') { // cc: limpa a linha e entra em INSERT
                push_undo(state);
                clear_redo_stack(state);
                char *l = state->buffer.lines[state->cursor.line];
                if (l) {
                    l[0] = '\0';
                    state->cursor.col = 0;
                    state->cursor.ideal_col = 0;
                    state->input.mode = INSERT;
                    state->buffer.is_dirty = true;
                }
            } else if (op == '>' || op == '<') { // >> ou << — N linhas
                int end_line = state->cursor.line + count - 1;
                if (end_line >= state->buffer.num_lines) end_line = state->buffer.num_lines - 1;
                push_undo(state); clear_redo_stack(state);
                for (int i = state->cursor.line; i <= end_line; i++) {
                    if (op == '>') editor_ident_line(state, i);
                    else           editor_unindent_line(state, i);
                }
                state->cursor.col = 0; state->cursor.ideal_col = 0;
                state->buffer.is_dirty = true;
            }
        } else { // Operador + Movimento — executa o motion N vezes
            int start_line = state->cursor.line;
            int start_col = state->cursor.col;

            // Executa o movimento N vezes
            for (int i = 0; i < count; i++) {
                EditorAction action = get_action_from_key(ch, false, false, 0);
                if (action != ACT_NONE) {
                    execute_action(action, state, should_exit);
                } else {
                    handle_normal_mode_key(state, ch);
                }
            }

            // Organiza os limites da seleção
            int sl, sc, el, ec;
            if (start_line < state->cursor.line || (start_line == state->cursor.line && start_col <= state->cursor.col)) {
                sl = start_line; sc = start_col;
                el = state->cursor.line; ec = state->cursor.col;
            } else {
                sl = state->cursor.line; sc = state->cursor.col;
                el = start_line; ec = start_col;
            }

            state->cursor.selection_start_line = sl;
            state->cursor.selection_start_col = sc;
            state->cursor.line = el;
            state->cursor.col = ec;

            if (op == 'd') {
                editor_delete_selection(state);
            } else if (op == 'y') {
                editor_yank_selection(state);
                state->cursor.visual_selection_mode = VISUAL_MODE_NONE;
            } else if (op == 'c') {
                editor_delete_selection(state);
                state->input.mode = INSERT;
            } else if (op == '>' || op == '<') { // >motion ou <motion
                push_undo(state); clear_redo_stack(state);
                for (int i = sl; i <= el; i++) {
                    if (op == '>') editor_ident_line(state, i);
                    else           editor_unindent_line(state, i);
                }
                state->cursor.line = sl; state->cursor.col = 0;
                state->cursor.ideal_col = 0; state->buffer.is_dirty = true;
            }
        }
    }
}


void process_editor_input(EditorState *state, wint_t ch, bool *should_exit) {
    local_history_check_idle_snapshot(state);
    A2_LOG(LOG_DEBUG, TAG_CORE, "Input: ch=%d, mode=%d, single=%d", ch, (int)state->input.mode, state->input.single_command_mode);

    // 1. Popup modes (LSP code action, movable diagnostic window)
    if (handle_lsp_code_action_input(state, ch) || handle_movable_popup_input(state, ch)) {
        return;
    }

    // 2. Filter Kitty APC sequences
    WINDOW *content_win = ACTIVE_WS->windows[ACTIVE_WS->active_window_idx]->content_win;
    if (check_and_consume_kitty_apc(content_win, ch)) {
        return;
    }

    if (!state->lsp.is_popup_movable && state->lsp.is_popup_visible && ch == KEY_MOUSE) {
        MEVENT event;
        if (getmouse(&event) == OK) {
            if (event.bstate & BUTTON1_CLICKED || event.bstate & BUTTON1_PRESSED) {
                if (event.y >= state->lsp.popup_y && event.y < state->lsp.popup_y + state->lsp.popup_height &&
                    event.x >= state->lsp.popup_x && event.x < state->lsp.popup_x + state->lsp.popup_width) {
                    state->lsp.is_popup_movable = true;
                    state->buffer.is_dirty = true;
                    return; // Enter movable mode and consume input
                }
            }
        }
    }

    // Reset spell hover on any action, unless popup is in movable mode or pinned
    if (!state->lsp.is_popup_movable && !state->lsp.is_popup_pinned) {
        state->spell.hover_pending = true;
        clock_gettime(CLOCK_MONOTONIC, &state->spell.hover_last_move);
        if (state->spell.hover_message) {
            free(state->spell.hover_message);
            state->spell.hover_message = NULL;
            state->buffer.is_dirty = true;
        }
    }

    state->image_hover.hover_pending = true;
    clock_gettime(CLOCK_MONOTONIC, &state->image_hover.hover_last_move);
    if (state->image_hover.image_is_visible) {
        hide_kitty_hover(&state->image_hover);
        state->buffer.is_dirty = true;
    }

    if (state->buffer.is_image) {
        if (state->input.mode != COMMAND) {
            state->input.mode = NORMAL;
        }
        state->input.single_command_mode = false;
    }

    // Force readonly buffers to stay in NORMAL mode (never allow INSERT)
    if (state->buffer.is_readonly && state->input.mode == INSERT) {
        state->input.mode = NORMAL;
    }

    // Manipulação especial para Ctrl+O para evitar reversão imediata.
    if (state->input.mode == INSERT && ch == 15) { // 15 é Ctrl+O
        state->input.mode = NORMAL;
        state->input.single_command_mode = true;
        editor_set_status_msg(state, "-- NORMAL (one command) --");
        return; // Sai imediatamente para esperar pelo próximo comando.
    }

    // Store initial window/workspace counts to detect if a window is closed.
    int initial_num_workspaces = workspace_manager.num_workspaces;
    int initial_num_windows = (initial_num_workspaces > 0) ? ACTIVE_WS->num_windows : 0;

    // Detect if current key triggers macro recording to avoid recording the 'stop' key
    bool is_ctrl_tmp = (ch > 0 && ch < 32 && ch != 10 && ch != 13 && ch != 9);
    EditorAction current_act = get_action_from_key(ch, false, is_ctrl_tmp, state->input.pending_sequence_key);

    if (state->input.is_recording_macro && current_act != ACT_MACRO_RECORD) {
        append_macro_char(state, ch);
    }
    EditorWindow* active_jw = ACTIVE_WS->windows[ACTIVE_WS->active_window_idx];
    WINDOW *active_win = active_jw->win;
    
    if (handle_completion_mode_input(state, ch, active_win)) {
        return;
    }
        
    if (ch == 27 || ch == 31) { // ESC or Alt
        nodelay(active_win, TRUE);
        wint_t next_ch;
        int get_result = wget_wch(active_win, &next_ch);
        nodelay(active_win, FALSE);

        if (get_result == ERR) { // Pure ESC
            bool action_taken = false;

            if (state->lsp.is_popup_pinned || state->lsp.is_popup_visible) {
                state->lsp.is_popup_pinned = false;
                state->lsp.is_popup_visible = false;
                if (state->lsp.diagnostic_popup) {
                    delwin(state->lsp.diagnostic_popup);
                    state->lsp.diagnostic_popup = NULL;
                }
                state->buffer.is_dirty = true;
                action_taken = true;
            }

            if (state->input.pending_sequence_key != 0) {
                state->input.pending_sequence_key = 0;
                editor_set_status_msg(state, "");
                action_taken = true;
            } else if (state->input.mode == INSERT || state->input.mode == VISUAL) {
                if (state->input.mode == INSERT && state->input.insert_repeat_count > 1 && state->input.insert_repeat_buf[0] != '\0') {
                    int count = state->input.insert_repeat_count - 1;
                    state->input.insert_repeat_count = 0;
                    char rep_buf[1024];
                    a2_strlcpy(rep_buf, state->input.insert_repeat_buf, sizeof(rep_buf));
                    state->input.insert_repeat_buf[0] = '\0';

                    for (int r = 0; r < count; r++) {
                        for (int i = 0; rep_buf[i] != '\0'; i++) {
                            if (rep_buf[i] == '\n') {
                                editor_handle_enter(state);
                            } else {
                                editor_insert_char(state, (wint_t)(unsigned char)rep_buf[i]);
                            }
                        }
                    }
                }
                state->input.mode = NORMAL;
                state->cursor.visual_selection_mode = VISUAL_MODE_NONE;
                action_taken = true;
            } else if (state->input.mode == NORMAL) {
                // Clear search highlight and any pending count on ESC in normal mode
                if (state->search.last_term[0] != '\0') {
                    state->search.last_term[0] = '\0';
                    state->buffer.is_dirty = true;
                    action_taken = true;
                }
                if (state->input.prefix_count != 0) {
                    state->input.prefix_count = 0;
                    editor_set_status_msg(state, "");
                    action_taken = true;
                }
            }

            if (state->cursor.is_moving) {
                state->cursor.is_moving = false;
                free(state->cursor.move_register);
                state->cursor.move_register = NULL;
                editor_set_status_msg(state, "Move cancelled.");
                action_taken = true;
            }

            if (!action_taken && state->num_extra_cursors > 0) {
                state->num_extra_cursors = 0;
                state->buffer.is_dirty = true;
            }
        } else { 
            // 1. If we have a pending leader, try to resolve it
            if (state->input.pending_sequence_key != 0) {
                EditorAction act = get_action_from_key(next_ch, false, false, state->input.pending_sequence_key);
                state->input.pending_sequence_key = 0;
                if (act != ACT_NONE) {
                    execute_action(act, state, should_exit);
                    goto check_single_command;
                }
            }

            // 2. Check if this key is a LEADER for any registered sequence
            if (is_leader_key(next_ch)) {
                state->input.pending_sequence_key = next_ch;
                editor_set_status_msg(state, "(Alt+%c)...", (char)next_ch);
                return;
            }

            // 3. Try global actions (Single Alt+Key or Sequence with Leader)
            EditorAction action = get_action_from_key(next_ch, true, false, 0);
            if (action == ACT_NONE && state->input.pending_sequence_key != 0) {
                // Try resolving sequence
                action = get_action_from_key(next_ch, false, false, state->input.pending_sequence_key);
                state->input.pending_sequence_key = 0;
            }

            if (action != ACT_NONE) {
                execute_action(action, state, should_exit);
                goto check_single_command;
            }

            // 4. If no action found, check if it's a prefix for sequences
            if (is_leader_key(next_ch)) {
                state->input.pending_sequence_key = next_ch;
                editor_set_status_msg(state, "(Alt+%lc)...", next_ch);
                return;
            } else if (next_ch == '\t') { 
                if (state->input.mode == VISUAL) {
                    int start_line, end_line;
                    if (state->cursor.selection_start_line < state->cursor.line) { start_line = state->cursor.selection_start_line; end_line = state->cursor.line; }
                    else { start_line = state->cursor.line; end_line = state->cursor.selection_start_line; }
                    for (int i = start_line; i <= end_line; i++) editor_ident_line(state, i);
                } else { editor_ident_line(state, state->cursor.line); }
                flushinp();
                goto check_single_command;
            }
        }
        return;
    }

    // Global Ctrl and Key check
    bool is_ctrl = (ch > 0 && ch < 32 && ch != 10 && ch != 13 && ch != 9); // Exclude Enter/Tab
    EditorAction global_act = get_action_from_key(ch, false, is_ctrl, 0);
    
    // FIX: Do not intercept global shortcuts if we are waiting for an operator (like the second 'y' in 'yy')
    if (global_act != ACT_NONE && state->input.mode != OPERATOR_PENDING) {
        bool should_execute = true;
        
        // No modo COMMAND ou INSERT, não interceptar teclas básicas (incluindo Setas)
        // a menos que tenham modificadores (Alt/Ctrl) ou sejam sequências de líder.
        if (state->input.mode == INSERT || state->input.mode == COMMAND) {
            KeyBinding *kb = &global_bindings[global_act];
            if (!kb->alt && !kb->ctrl && kb->leader == 0) {
                should_execute = false;
            }
        }

        if (should_execute) {
            execute_action(global_act, state, should_exit);
            goto check_single_command;
        }
    }
    if (ch == KEY_MOUSE) {
        MEVENT event;
        if (getmouse(&event) == OK) {
            if (event.bstate & BUTTON2_CLICKED || event.bstate & BUTTON2_PRESSED) {
                Workspace *ws = ACTIVE_WS;
                EditorWindow *jw = ws->windows[ws->active_window_idx];
                if (jw && jw->type == WINDOW_TYPE_EDITOR && jw->state == state) {
                    int beg_y, beg_x;
                    getbegyx(jw->win, beg_y, beg_x);
                    int win_y = event.y - beg_y;
                    int win_x = event.x - beg_x;
                    int border_offset = (ws->num_windows > 1) ? 1 : 0;
                    int line_number_width = snprintf(NULL, 0, "%d", state->buffer.num_lines) + 1;
                    if (line_number_width < 4) line_number_width = 4;
                    int click_line = state->view.top_line + (win_y - border_offset);
                    int visual_click_col = state->view.left_col + (win_x - border_offset - line_number_width);
                    if (click_line >= 0 && click_line < state->buffer.num_lines && visual_click_col >= 0) {
                        int click_col = get_byte_col(state->buffer.lines[click_line], visual_click_col);
                        if (state->num_extra_cursors < MAX_EXTRA_CURSORS) {
                            state->extra_cursors[state->num_extra_cursors].line = click_line;
                            state->extra_cursors[state->num_extra_cursors].col = click_col;
                            state->num_extra_cursors++;
                            state->buffer.is_dirty = true;
                        }
                    }
                }
            }
        }
    }

    switch (state->input.mode) {
        case VISUAL:
            handle_visual_mode_key(state, ch);
            break;
        case NORMAL:
            handle_normal_mode_key(state, ch);
            break;
        case OPERATOR_PENDING:
            handle_operator_pending_mode(state, ch, should_exit);
            break;
        case INSERT:
            handle_insert_mode_key(state, ch);
            break;
        case COMMAND:
            handle_command_mode_key(state, ch, should_exit);
            break;
    }
        
check_single_command:
    // After processing input, validate if the state is still valid.
    // 1. Check if the window/workspace counts changed (closed window).
    // 2. Check if the state pointer is still the active one (reloaded project).
    if (workspace_manager.num_workspaces < initial_num_workspaces ||
        (initial_num_workspaces > 0 && ACTIVE_WS->num_windows < initial_num_windows) ||
        (workspace_manager.num_workspaces > 0 && ACTIVE_WS->num_windows > 0 && 
         ACTIVE_WS->windows[ACTIVE_WS->active_window_idx]->state != state)) {
        return;
    }
        
    // After processing an input key, check if we need to revert from single command mode.
    if (state->input.single_command_mode) {
        // If the command resulted in staying in NORMAL mode (e.g., a movement)
        // or finishing an operator (e.g., 'yy'), then revert to INSERT mode.
        if (state->input.mode == NORMAL) {
            state->input.mode = INSERT;
            state->input.single_command_mode = false;
            editor_set_status_msg(state, "");
        }
        // If the command switched to another major mode (like COMMAND or VISUAL),
        // respect that new mode and just cancel the single command behavior.
        else if (state->input.mode == COMMAND || state->input.mode == INSERT) {
            state->input.single_command_mode = false;
        }
        // If we are in OPERATOR_PENDING, we do nothing and wait for the next keypress
        // to complete the operation.
    }
}    

bool handle_global_shortcut(int ch, bool alt, bool ctrl, bool *should_exit) {
    EditorAction action = get_action_from_key(ch, alt, ctrl, 0);
    if (action != ACT_NONE && is_global_action(action)) {
        EditorWindow *active_jw = ACTIVE_WS->windows[ACTIVE_WS->active_window_idx];
        execute_action(action, active_jw->state, should_exit);
        return true;
    }
    return false;
}
