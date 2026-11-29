#include "lsp_client.h"
#include "defs.h"
#include "others.h"
#include "cache.h"
#include "fileio.h" // Para load_file()
#include "project.h"
#include "logger.h"
#include "lsp_watchdog.h"
#include "io_utils.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <jansson.h>
#include <ctype.h>
#include <strings.h>
#include <limits.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>

// Forward declaration to resolve implicit declaration warning
void get_word_at_cursor(EditorState *state, char *buffer, size_t buffer_size);

// LSP positions use UTF-16 code units unless another encoding was negotiated.
int get_character_col_from_byte(const char *line, int byte_col) {
    if (!line) return 0;
    int units = 0;
    size_t len = strlen(line);
    if (byte_col < 0) byte_col = 0;
    if ((size_t)byte_col > len) byte_col = (int)len;
    for (int i = 0; i < byte_col;) {
        unsigned char c = (unsigned char)line[i];
        int n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 :
                (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        if (i + n > byte_col || i + n > (int)len) break;
        unsigned int cp = c & (n == 1 ? 0x7f : n == 2 ? 0x1f : n == 3 ? 0x0f : 0x07);
        for (int j = 1; j < n; j++) cp = (cp << 6) | ((unsigned char)line[i + j] & 0x3f);
        units += cp > 0xffff ? 2 : 1;
        i += n;
    }
    return units;
}

static int get_byte_col_from_lsp(const char *line, int character) {
    if (!line || character <= 0) return 0;
    int units = 0;
    for (int i = 0; line[i];) {
        unsigned char c = (unsigned char)line[i];
        int n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 :
                (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        unsigned int cp = c & (n == 1 ? 0x7f : n == 2 ? 0x1f : n == 3 ? 0x0f : 0x07);
        int valid = 1;
        for (int j = 1; j < n; j++) {
            if (!line[i + j] || ((unsigned char)line[i + j] & 0xc0) != 0x80) { valid = 0; break; }
            cp = (cp << 6) | ((unsigned char)line[i + j] & 0x3f);
        }
        if (!valid) n = 1;
        int width = valid && cp > 0xffff ? 2 : 1;
        if (units + width > character) return i;
        units += width;
        i += n;
        if (units == character) return i;
    }
    return (int)strlen(line);
}

typedef struct LspReceiveBuffer {
    EditorState *owner;
    char *data;
    size_t length, capacity;
    struct LspReceiveBuffer *next;
} LspReceiveBuffer;
static LspReceiveBuffer *lsp_receive_buffers;

static void lsp_forget_receive_buffer(EditorState *state) {
    LspReceiveBuffer **link = &lsp_receive_buffers;
    while (*link) {
        if ((*link)->owner == state) {
            LspReceiveBuffer *old = *link;
            *link = old->next;
            free(old->data);
            free(old);
            return;
        }
        link = &(*link)->next;
    }
}

static LspReceiveBuffer *lsp_get_receive_buffer(EditorState *state) {
    if (!state) return NULL;
    for (LspReceiveBuffer *rx = lsp_receive_buffers; rx; rx = rx->next) {
        if (rx->owner == state) return rx;
    }

    LspReceiveBuffer *rx = calloc(1, sizeof(*rx));
    if (!rx) return NULL;
    rx->owner = state;
    rx->next = lsp_receive_buffers;
    lsp_receive_buffers = rx;
    return rx;
}

static char *lsp_path_from_uri(const char *uri) {
    if (!uri) return NULL;
    const char *src = strncmp(uri, "file://", 7) == 0 ? uri + 7 : uri;
    size_t len = strlen(src);
    char *path = malloc(len + 1);
    if (!path) return NULL;
    size_t out = 0;
    for (size_t i = 0; i < len; i++) {
        if (src[i] == '%' && i + 2 < len && isxdigit((unsigned char)src[i + 1]) &&
            isxdigit((unsigned char)src[i + 2])) {
            char hex[3] = { src[i + 1], src[i + 2], '\0' };
            path[out++] = (char)strtol(hex, NULL, 16);
            i += 2;
        } else path[out++] = src[i];
    }
    path[out] = '\0';
    return path;
}

#ifndef max
#define max(a, b) ((a) > (b) ? (a) : (b))
#endif
#ifndef min
#define min(a, b) ((a) < (b) ? (a) : (b))
#endif

// implementation of the LSP Client with full JSON parsing

// Creates an LSP message
LspMessage* lsp_create_message() {
    LspMessage *msg = malloc(sizeof(LspMessage));
    msg->jsonrpc = strdup("2.0");
    msg->id = NULL;
    msg->method = NULL;
    msg->params = NULL;
    msg->result = NULL;
    msg->error = NULL;
    return msg;
}

// Frees an LSP message
void lsp_free_message(LspMessage *msg) {
    if (!msg) return;
    
    free(msg->jsonrpc);
    if (msg->id) free(msg->id);
    if (msg->method) free(msg->method);
    if (msg->params) json_decref(msg->params);
    if (msg->result) json_decref(msg->result);
    if (msg->error) json_decref(msg->error);
    
    free(msg);
}

// Parse the LSP message from a JSON string and return an LspMessage struct
LspMessage* lsp_parse_message(const char *json_str) {
    json_error_t error;
    json_t *root = json_loads(json_str, 0, &error);
    
    if (!root) {
        fprintf(stderr, "JSON parse error: %s\n", error.text);
        return NULL;
    }
    
    LspMessage *msg = lsp_create_message();
    
    // Parse jsonrpc
    json_t *jsonrpc = json_object_get(root, "jsonrpc");
    if (jsonrpc && json_is_string(jsonrpc)) {
        free(msg->jsonrpc);
        msg->jsonrpc = strdup(json_string_value(jsonrpc));
    }
    
    // Parse id
    json_t *id = json_object_get(root, "id");
    if (id) {
        if (json_is_string(id)) {
            msg->id = strdup(json_string_value(id));
        } else if (json_is_integer(id)) {
            char id_buf[32];
            snprintf(id_buf, sizeof(id_buf), "%lld", (long long)json_integer_value(id));
            msg->id = strdup(id_buf);
        }
    }
    
    // Parse method
    json_t *method = json_object_get(root, "method");
    if (method && json_is_string(method)) {
        msg->method = strdup(json_string_value(method));
    }
    
    // Parse params
    msg->params = json_object_get(root, "params");
    if (msg->params) json_incref(msg->params);
    
    // Parse result
    msg->result = json_object_get(root, "result");
    if (msg->result) json_incref(msg->result);
    
    // Parse error
    msg->error = json_object_get(root, "error");
    if (msg->error) json_incref(msg->error);
    
    json_decref(root);
    return msg;
}

// Serializes an LspMessage to JSON
char* lsp_serialize_message(LspMessage *msg) {
    json_t *root = json_object();
    
    // Add jsonrpc
    json_object_set_new(root, "jsonrpc", json_string(msg->jsonrpc));
    
    // Add id
    if (msg->id) {
        // Try to parse as integer first
        char *endptr;
        long long id_num = strtoll(msg->id, &endptr, 10);
        if (*endptr == '\0') {
            json_object_set_new(root, "id", json_integer(id_num));
        } else {
            json_object_set_new(root, "id", json_string(msg->id));
        }
    }
    
    // Add method
    if (msg->method) {
        json_object_set_new(root, "method", json_string(msg->method));
    }
    
    // Add params - using json_object_set to not transfer ownership
    if (msg->params) {
        json_object_set(root, "params", msg->params);
    }
    
    // Add result - using json_object_set to not transfer ownership
    if (msg->result) {
        json_object_set(root, "result", msg->result);
    }
    
    // Add error - using json_object_set to not transfer ownership
    if (msg->error) {
        json_object_set(root, "error", msg->error);
    }
    
    char *json_str = json_dumps(root, JSON_COMPACT);
    json_decref(root);
    return json_str;
}

// Parses LSP diagnostics
void lsp_parse_diagnostics(EditorState *state, const char *json_response) {
    lsp_log("=== START DIAGNOSTICS PARSING ===\n");
    lsp_log("JSON received: %s\n", json_response);
    
    LspMessage *msg = lsp_parse_message(json_response);
    if (!msg) {
        lsp_log("Failed to parse JSON message\n");
        return;
    }
    
    if (!msg->params) {
        lsp_log("No params in message\n");
        lsp_free_message(msg);
        return;
    }
    
    // Detailed log of parameters
    char *params_str = json_dumps(msg->params, JSON_INDENT(2));
    lsp_log("Params: %s\n", params_str);
    free(params_str);
    lsp_log("Parsing diagnostics: %s\n", json_response);
    lsp_log("Debug: Received diagnostic message\n");
    lsp_log("Drawing %d diagnostics\n", state->lsp.document->diagnostics_count);
    if (!msg || !msg->params) {
        lsp_free_message(msg);
        return;
    }
    lsp_log("Debug: Received diagnostic message\n");
    // Clean up existing diagnostics
    lsp_cleanup_diagnostics(state);
        
    static int diagnostic_counter = 0;
    if (state->lsp.enabled) {
        if (diagnostic_counter++ % 100 == 0) {
            lsp_request_diagnostics(state);
            }
    }
    
    // Get diagnostics array from params
    json_t *diagnostics = json_object_get(msg->params, "diagnostics");
    if (!diagnostics || !json_is_array(diagnostics)) {
        lsp_free_message(msg);
        return;
    }
    
    size_t num_diagnostics = json_array_size(diagnostics);
    if (num_diagnostics > 0) {
        state->lsp.document->diagnostics = malloc(num_diagnostics * sizeof(LspDiagnostic));
        state->lsp.document->diagnostics_count = num_diagnostics;
        
        for (size_t i = 0; i < num_diagnostics; i++) {
            json_t *diag_obj = json_array_get(diagnostics, i);
            LspDiagnostic *diag = &state->lsp.document->diagnostics[i];
            
            // Initialize with defaults
            diag->range.start.line = 0;
            diag->range.start.character = 0;
            diag->range.end.line = 0;
            diag->range.end.character = 0;
            diag->severity = LSP_SEVERITY_ERROR;
            diag->message = NULL;
            diag->code = NULL;
            
            // Parse range
            json_t *range = json_object_get(diag_obj, "range");
            if (range) {
                json_t *start = json_object_get(range, "start");
                if (start) {
                    json_t *line = json_object_get(start, "line");
                    json_t *character = json_object_get(start, "character");
                    if (json_is_integer(line)) diag->range.start.line = json_integer_value(line);
                    if (json_is_integer(character)) diag->range.start.character = json_integer_value(character);
                }
                
                json_t *end = json_object_get(range, "end");
                if (end) {
                    json_t *line = json_object_get(end, "line");
                    json_t *character = json_object_get(end, "character");
                    if (json_is_integer(line)) diag->range.end.line = json_integer_value(line);
                    if (json_is_integer(character)) diag->range.end.character = json_integer_value(character);
                }
            }
            
            // Parse severity
            json_t *severity = json_object_get(diag_obj, "severity");
            if (json_is_integer(severity)) {
                diag->severity = json_integer_value(severity);
            }
            
            // Parse message
            json_t *message = json_object_get(diag_obj, "message");
            if (json_is_string(message)) {
                diag->message = strdup(json_string_value(message));
            } else {
                diag->message = strdup("Unknown error");
            }
            
            // Parse code
            json_t *code = json_object_get(diag_obj, "code");
            if (code) {
                if (json_is_string(code)) {
                    diag->code = strdup(json_string_value(code));
                } else if (json_is_integer(code)) {
                    char code_buf[32];
                    snprintf(code_buf, sizeof(code_buf), "%lld", (long long)json_integer_value(code));
                    diag->code = strdup(code_buf);
                } else {
                    diag->code = strdup("unknown");
                }
            }
            else {
                diag->code = strdup("unknown");
            }
        }
    }
    
    lsp_free_message(msg);
    lsp_log("Debug: %d diagnostics processed\n", state->lsp.document->diagnostics_count);

    if (state->buffer.dirty_lines) {
        for (int i = 0; i < state->buffer.num_lines && i < state->buffer.dirty_lines_cap; i++) {
            state->buffer.dirty_lines[i] = true;
        }
    }
}

void process_lsp_status(EditorState *state) {
    if (state->lsp.enabled && state->lsp.client) {
        editor_set_status_msg(state, "LSP active for %s (PID: %d)", 
                state->lsp.client->languageId, state->lsp.client->server_pid);
    } else {
        editor_set_status_msg(state, "LSP not active");
    }
}

void process_lsp_hover(EditorState *state) {
    if (!lsp_is_available(state)) {
        editor_set_status_msg(state, "LSP not available");
        return;
    }
    
    char current_word[100];
    get_word_at_cursor(state, current_word, sizeof(current_word));
    
    if (current_word[0] != '\0') {
        // Basic simulation - in practice, it would send a hover request to the LSP
        editor_set_status_msg(state, "Information about: %s", current_word);
    } else {
        editor_set_status_msg(state, "No symbol under cursor");
    }
}

void process_lsp_symbols(EditorState *state) {
    if (!lsp_is_available(state)) {
        editor_set_status_msg(state, "LSP not available");
        return;
    }
    
    // Basic simulation - count functions and variables
    int function_count = 0;
    int variable_count = 0;
    
    for (int i = 0; i < state->buffer.num_lines; i++) {
        if (state->buffer.lines[i]) {
            // Search for functions
            if (strstr(state->buffer.lines[i], "(") && strstr(state->buffer.lines[i], ")")) {
                if (strstr(state->buffer.lines[i], "void") || strstr(state->buffer.lines[i], "int") ||
                    strstr(state->buffer.lines[i], "char") || strstr(state->buffer.lines[i], "float") ||
                    strstr(state->buffer.lines[i], "double")) {
                    function_count++;
                }
            }
            // Search for variables (simplified)
            if (strstr(state->buffer.lines[i], "=") && 
                (strstr(state->buffer.lines[i], "int") || strstr(state->buffer.lines[i], "char") ||
                 strstr(state->buffer.lines[i], "float") || strstr(state->buffer.lines[i], "double"))) {
                variable_count++;
            }
        }
    }
    
    editor_set_status_msg(state, "Symbols: %d functions, %d variables", 
            function_count, variable_count);
}



void lsp_did_change(EditorState *state) {
    if (!lsp_is_available(state)) return;

    // Immediately clears old diagnostics so the UI is updated.
    // The new diagnostics will come from the LSP server.
    lsp_cleanup_diagnostics(state);
    
    state->lsp.document->needs_update = true;
    state->lsp.document->version++;
    
    // Sends the change notification immediately to get quick feedback.
    lsp_send_did_change(state);
}


void lsp_did_save(EditorState *state) {
    if (!lsp_is_available(state)) return;
    
    char *uri = lsp_get_uri_from_path(state->buffer.filename);
    if (!uri) return;
    
    char *save_msg = "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didSave\",\"params\":{\"textDocument\":{\"uri\":\"%s\"}}}";
    char save_buf[1024];
    snprintf(save_buf, sizeof(save_buf), save_msg, uri);
    
    if (!a2_write_all(state->lsp.client->stdin_fd, save_buf, strlen(save_buf))) {
        A2_LOG(LOG_WARN, TAG_LSP, "Failed to send didSave notification: %s", strerror(errno));
    }
    
    free(uri); // Free the memory allocated for the URI
}


void lsp_shutdown(EditorState *state) {
    if (!state) return;
    lsp_forget_receive_buffer(state);
    if (!state->lsp.client) return;

    /* Free any cached code actions before tearing down the connection */
    lsp_free_code_actions(state);

    if ((uintptr_t)state->lsp.client < 0x1000) {
        state->lsp.client = NULL;
        return;
    }

    if (state->lsp.client->stdin_fd != -1) {
        char *shutdown_msg = "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":{}}";
        if (!a2_write_all(state->lsp.client->stdin_fd, shutdown_msg, strlen(shutdown_msg))) {
            A2_LOG(LOG_WARN, TAG_LSP, "Failed to send LSP shutdown notification: %s", strerror(errno));
        }
        char *exit_msg = "{\"jsonrpc\":\"2.0\",\"method\":\"exit\",\"params\":{}}";
        if (!a2_write_all(state->lsp.client->stdin_fd, exit_msg, strlen(exit_msg))) {
            A2_LOG(LOG_WARN, TAG_LSP, "Failed to send LSP exit notification: %s", strerror(errno));
        }
    }

    if (state->lsp.client->stdin_fd != -1) {
        close(state->lsp.client->stdin_fd);
        state->lsp.client->stdin_fd = -1;
    }
    if (state->lsp.client->stdout_fd != -1) {
        close(state->lsp.client->stdout_fd);
        state->lsp.client->stdout_fd = -1;
    }
    if (state->lsp.client->stderr_fd != -1) {
        close(state->lsp.client->stderr_fd);
        state->lsp.client->stderr_fd = -1;
    }

    if (state->lsp.client->server_pid != -1) {
        // Use WNOHANG to prevent blocking if the server is slow to exit.
        // The main loop's waitpid will clean up the zombie process later.
        waitpid(state->lsp.client->server_pid, NULL, WNOHANG);
        state->lsp.client->server_pid = -1;
    }

    if (state->lsp.client->languageId) {
        free(state->lsp.client->languageId);
        state->lsp.client->languageId = NULL;
    }
    if (state->lsp.client->rootUri) {
        free(state->lsp.client->rootUri);
        state->lsp.client->rootUri = NULL;
    }
    if (state->lsp.client->workspaceFolders) {
        free(state->lsp.client->workspaceFolders);
        state->lsp.client->workspaceFolders = NULL;
    }
    if (state->lsp.client->compilerFlags) {
        free(state->lsp.client->compilerFlags);
        state->lsp.client->compilerFlags = NULL;
    }
    if (state->lsp.client->compilationDatabase) {
        free(state->lsp.client->compilationDatabase);
        state->lsp.client->compilationDatabase = NULL;
    }

    free(state->lsp.client);
    state->lsp.client = NULL;
    state->lsp.enabled = false;

    lsp_free_document_state(state);
}

void lsp_did_open(EditorState *state) {
    if (!lsp_is_available(state)) return;
    
    lsp_log("Sending didOpen for: %s\n", state->buffer.filename);
    
    // Build the file content
    size_t total_length = 0;
    for (int i = 0; i < state->buffer.num_lines; i++) {
        if (state->buffer.lines[i]) {
            total_length += strlen(state->buffer.lines[i]) + 1; // +1 for newline
        }
    }
    
    char *content = malloc(total_length + 1);
    if (!content) return;
    
    content[0] = '\0';
    for (int i = 0; i < state->buffer.num_lines; i++) {
        if (state->buffer.lines[i]) {
            strcat(content, state->buffer.lines[i]);
            strcat(content, "\n");
        }
    }
    
    // Escape content for JSON
    char *escaped_content = json_escape_string(content);
    free(content);
    
    if (!escaped_content) {
        lsp_log("Failed to escape content for didOpen\n");
        return;
    }
    
    // Create didOpen message
    char *uri = lsp_get_uri_from_path(state->buffer.filename);
    char *open_msg_format = "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"%s\",\"languageId\":\"%s\",\"version\":1,\"text\":\"%s\"}}}";
    
    size_t needed_size = snprintf(NULL, 0, open_msg_format, uri, state->lsp.client->languageId, escaped_content) + 1;
    char *open_buf = malloc(needed_size);
    if (!open_buf) {
        lsp_log("Failed to allocate buffer for didOpen\n");
        free(uri);
        free(escaped_content);
        return;
    }
    snprintf(open_buf, needed_size, open_msg_format, uri, state->lsp.client->languageId, escaped_content);
    
    lsp_log("didOpen message: %s\n", open_buf);
    
    // Send the message
    lsp_send_message(state, open_buf);
    
    free(open_buf);
    free(uri);
    free(escaped_content);
    
    // Initialize the document state if it doesn't exist
    if (!state->lsp.document) {
        lsp_init_document_state(state);
    }
    state->lsp.document->needs_update = false;
}

char* json_escape_string(const char *str) {
    if (!str) return strdup("");
    
    // Calculate the required size for the escaped string
    size_t len = strlen(str);
    size_t escaped_len = 0;
    
    // First pass: calculate the required size
    for (size_t i = 0; i < len; i++) {
        switch (str[i]) {
            case '"': case '\\': case '\b': case '\f': 
            case '\n': case '\r': case '\t':
                escaped_len += 2; // \ + special character
                break;
            default:
                if (str[i] < 0x20 || str[i] > 0x7E) {
                    escaped_len += 6; // \uXXXX
                } else {
                    escaped_len += 1;
                }
                break;
        }
    }
    
    // Allocate memory for the escaped string
    char *escaped = malloc(escaped_len + 1);
    if (!escaped) return NULL;
    
    // Second pass: do the escaping
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        switch (str[i]) {
            case '"': 
                escaped[j++] = '\\'; escaped[j++] = '"'; 
                break;
            case '\\': 
                escaped[j++] = '\\'; escaped[j++] = '\\'; 
                break;
            case '\b': 
                escaped[j++] = '\\'; escaped[j++] = 'b'; 
                break;
            case '\f': 
                escaped[j++] = '\\'; escaped[j++] = 'f'; 
                break;
            case '\n': 
                escaped[j++] = '\\'; escaped[j++] = 'n'; 
                break;
            case '\r': 
                escaped[j++] = '\\'; escaped[j++] = 'r'; 
                break;
            case '\t': 
                escaped[j++] = '\\'; escaped[j++] = 't'; 
                break;
            default:
                if (str[i] < 0x20 || str[i] > 0x7E) {
                    // Non-ASCII character: use Unicode escape
                    snprintf(escaped + j, 7, "\\u%04x", (unsigned char)str[i]);
                    j += 6;
                } else {
                    escaped[j++] = str[i];
                }
                break;
        }
    }
    escaped[j] = '\0';
    
    return escaped;
}

void lsp_request_diagnostics(EditorState *state) {
    if (!lsp_is_available(state)) return;
    
    // clangd sends diagnostics automatically after didChange
    // We don't need to request them explicitly
    lsp_log("Diagnostics will be sent automatically by clangd\n");
}

void lsp_force_diagnostics(EditorState *state) {
    if (!lsp_is_available(state)) return;
    
    // Just sends didChange, clangd will automatically respond with diagnostics
    lsp_send_did_change(state);
    lsp_log("Forcing diagnostics update via didChange\n");
}

LspDiagnostic* get_diagnostic_under_cursor(EditorState *state) {
    if (!state->lsp.document || state->lsp.document->diagnostics_count == 0) {
        return NULL;
    }

    // Converts the cursor column from bytes to characters before comparing
    int cursor_char_col = get_character_col_from_byte(
        state->buffer.lines[state->cursor.line],
        state->cursor.col);

    for (int i = 0; i < state->lsp.document->diagnostics_count; i++) {
        LspDiagnostic *diag = &state->lsp.document->diagnostics[i];
        if (state->cursor.line == diag->range.start.line && 
            cursor_char_col >= diag->range.start.character && 
            cursor_char_col <= diag->range.end.character) {
            return diag;
        }
    }
    return NULL;
}

void process_lsp_restart(EditorState *state) {
    if (state->lsp.client) {
        lsp_shutdown(state);
    }
    if (state->lsp.enabled) {
        napms(500);
        lsp_did_open(state);
    }
    if (state->lsp.enabled) {
        lsp_did_open(state);
    }
    editor_set_status_msg(state, "LSP restarted");
}

void process_lsp_diagnostics(EditorState *state) {
    if (!lsp_is_available(state)) {
        editor_set_status_msg(state, "LSP not available");
        return;
    }
    
    if (state->lsp.document && state->lsp.document->diagnostics_count > 0) {
        // Show the first diagnostic as an example
        LspDiagnostic *diag = &state->lsp.document->diagnostics[0];
        editor_set_status_msg(state, "Diagnostic: %s (Line %d)", 
                diag->message, diag->range.start.line + 1);
    } else {
        editor_set_status_msg(state, "No diagnostics found");
    }
}

void process_lsp_definition(EditorState *state) {
    if (!lsp_is_available(state)) {
        editor_set_status_msg(state, "LSP not available");
        return;
    }

    LspMessage *msg = lsp_create_message();
    msg->id = strdup("2"); // ID para a resposta de "definição"
    msg->method = strdup("textDocument/definition");

    json_t *params = json_object();
    json_t *textDocument = json_object();
    json_object_set_new(textDocument, "uri", json_string(state->lsp.document->uri));
    json_object_set_new(params, "textDocument", textDocument);

    json_t *position = json_object();
    json_object_set_new(position, "line", json_integer(state->cursor.line));
    int cursor_character = 0;
    if (state->cursor.line >= 0 && state->cursor.line < state->buffer.num_lines)
        cursor_character = get_character_col_from_byte(
            state->buffer.lines[state->cursor.line], state->cursor.col);
    json_object_set_new(position, "character", json_integer(cursor_character));
    json_object_set_new(params, "position", position);
    
    msg->params = params;

    char *json_str = lsp_serialize_message(msg);
    lsp_send_message(state, json_str);

    free(json_str);
    lsp_free_message(msg);
    editor_set_status_msg(state, "Sent 'go to definition' request...");
}

void process_lsp_references(EditorState *state) {
    if (!lsp_is_available(state)) {
        editor_set_status_msg(state, "LSP not available");
        return;
    }
    
    // Simplified implementation
    char current_word[100];
    get_word_at_cursor(state, current_word, sizeof(current_word));
    
    int count = 0;
    for (int i = 0; i < state->buffer.num_lines; i++) {
        if (strstr(state->buffer.lines[i], current_word)) {
            count++;
        }
    }
    
    editor_set_status_msg(state, "%d references found for %s", count, current_word);
}

void process_lsp_rename(EditorState *state, const char *new_name) {
    if (!lsp_is_available(state)) {
        editor_set_status_msg(state, "LSP not available");
        return;
    }
    
    // Simplified implementation - rename in the file itself
    char current_word[100];
    get_word_at_cursor(state, current_word, sizeof(current_word));
    
    if (strlen(new_name) == 0) {
        editor_set_status_msg(state, "Invalid name for rename");
        return;
    }
    
    int count = 0;
    for (int i = 0; i < state->buffer.num_lines; i++) {
        if (state->buffer.lines[i]) {
            char *pos = state->buffer.lines[i];
            while ((pos = strstr(pos, current_word)) != NULL) {
                // Check if it is a whole word (not part of another word)
                if ((pos == state->buffer.lines[i] || !isalnum(pos[-1])) && 
                    !isalnum(pos[strlen(current_word)])) {
                    // Replace the word
                    char new_line[MAX_LINE_LEN];
                    strncpy(new_line, state->buffer.lines[i], pos - state->buffer.lines[i]);
                    new_line[pos - state->buffer.lines[i]] = '\0';
                    strcat(new_line, new_name);
                    strcat(new_line, pos + strlen(current_word));
                    
                    free(state->buffer.lines[i]);
                    state->buffer.lines[i] = strdup(new_line);
                    count++;
                }
                pos += strlen(current_word);
            }
        }
    }
    
    editor_set_status_msg(state, "Renamed %s to %s (%d occurrences)", 
            current_word, new_name, count);
    state->buffer.modified = true;
}

// Helper function to get the word under the cursor
void get_word_at_cursor(EditorState *state, char *buffer, size_t buffer_size) {
    if (state->cursor.line < 0 || state->cursor.line >= state->buffer.num_lines) {
        buffer[0] = '\0';
        return;
    }
    
    char *line = state->buffer.lines[state->cursor.line];
    if (!line || state->cursor.col >= (int)strlen(line)) {
        buffer[0] = '\0';
        return;
    }
    
    // Find the start of the word
    int start = state->cursor.col;
    while (start > 0 && isalnum(line[start - 1])) {
        start--;
    }
    
    // Find the end of the word
    int end = state->cursor.col;
    int line_len = (int)strlen(line);
    while (end < line_len && isalnum(line[end])) {
        end++;
    }
    
    // Copy the word
    int length = end - start;
    if (length > 0 && (size_t)length < buffer_size) {
        strncpy(buffer, line + start, length);
        buffer[length] = '\0';
    } else {
        buffer[0] = '\0';
    }
}

void lsp_initialize(EditorState *state) {
    if (g_safe_mode) return;
    
    if (state->lsp.client) {
        lsp_shutdown(state);
    }
    state->lsp.init_time = time(NULL);
    state->lsp.init_retries = 0;

    state->lsp.client = malloc(sizeof(LspClient));
    if (!state->lsp.client) {
        editor_set_status_msg(state, "Allocation error for LSP");
        return;
    }
    memset(state->lsp.client, 0, sizeof(LspClient)); // Initialize with zeros

    bool lsp_will_be_enabled = false;
    const char *ext = strrchr(state->buffer.filename, '.');

    // Determine languageId and if LSP will be used
    if (ext) {
        if (strcmp(ext, ".c") == 0 || strcmp(ext, ".h") == 0) {
            state->lsp.client->languageId = strdup("c");
            lsp_will_be_enabled = true;
        } else if (strcmp(ext, ".cpp") == 0 || strcmp(ext, ".hpp") == 0 || strcmp(ext, ".cxx") == 0 || strcmp(ext, ".hxx") == 0) {
            state->lsp.client->languageId = strdup("cpp");
            lsp_will_be_enabled = true;
        } else if (strcmp(ext, ".py") == 0) {
            state->lsp.client->languageId = strdup("python");
            lsp_will_be_enabled = true;
        } else {
            state->lsp.client->languageId = strdup("plaintext");
        }
    } else {
        state->lsp.client->languageId = strdup("plaintext");
    }

    if (!state->lsp.client->languageId) {
        editor_set_status_msg(state, "Allocation error for languageId");
        free(state->lsp.client);
        state->lsp.client = NULL;
        return;
    }

    // Spell Check Policy
    bool enable_spell_check = ((ext && strcmp(ext, ".txt") == 0) || !lsp_will_be_enabled) && global_config.spell_checker_enabled;

    if (enable_spell_check && global_config.default_spell_lang[0] != '\0') {
        spell_checker_load_dict(&state->spell.checker, global_config.default_spell_lang);
    } else {
        spell_checker_unload_dict(&state->spell.checker);
    }

    // Now, proceed with LSP initialization if needed
    if (!lsp_will_be_enabled || !global_config.lsp_enabled) {
        free(state->lsp.client->languageId);
        free(state->lsp.client);
        state->lsp.client = NULL;
        state->lsp.enabled = false;
        return;
    }
    
    // Start the LSP server (clangd for C/C++)
    int stdin_pipe[2], stdout_pipe[2], stderr_pipe[2];
    
    if (pipe(stdin_pipe) != 0 || pipe(stdout_pipe) != 0 || pipe(stderr_pipe) != 0) {
        editor_set_status_msg(state, "Error creating pipes for LSP");
        free(state->lsp.client->languageId);
        free(state->lsp.client);
        state->lsp.client = NULL;
        return;
    }
    
    pid_t pid = fork();
    if (pid == 0) {
        // Child process
        close(stdin_pipe[1]);
        close(stdout_pipe[0]);
        close(stderr_pipe[0]);
        
        dup2(stdin_pipe[0], STDIN_FILENO);
        dup2(stdout_pipe[1], STDOUT_FILENO);
        dup2(stderr_pipe[1], STDERR_FILENO);
        
        // Close all other file descriptors
        for (int i = 3; i < 1024; i++) {
            close(i);
        }
        
        // Start the LSP server
        // In lsp_initialize, use optimized arguments:
        
        if (strcmp(state->lsp.client->languageId, "c") == 0 || strcmp(state->lsp.client->languageId, "cpp") == 0) {
            execlp("clangd", "clangd", 
                   "--background-index", 
                   "--log=error",
                   "--pretty",
                   NULL);
        } else if (strcmp(state->lsp.client->languageId, "python") == 0) {
            execlp("pylsp", "pylsp", NULL);
        }
        exit(1);
    } else if (pid > 0) {
        // Parent process
        close(stdin_pipe[0]);
        close(stdout_pipe[1]);
        close(stderr_pipe[1]);
        
        state->lsp.client->server_pid = pid;
        state->lsp.client->stdin_fd = stdin_pipe[1];
        state->lsp.client->stdout_fd = stdout_pipe[0];
        state->lsp.client->stderr_fd = stderr_pipe[0];
        
        fcntl(state->lsp.client->stdout_fd, F_SETFL, O_NONBLOCK);
        fcntl(state->lsp.client->stderr_fd, F_SETFL, O_NONBLOCK);
        
        lsp_init_document_state(state);
        lsp_send_initialize(state);
        
        editor_set_status_msg(state, "LSP initialized for %s", state->lsp.client->languageId);
        state->lsp.enabled = true;
        state->lsp.client->initialized = false;
    } else {
        editor_set_status_msg(state, "Error starting LSP: %s", strerror(errno));
        
        // Close pipes and free resources
        close(stdin_pipe[0]);
        close(stdin_pipe[1]);
        close(stdout_pipe[0]);
        close(stdout_pipe[1]);
        close(stderr_pipe[0]);
        close(stderr_pipe[1]);
        
        free(state->lsp.client->languageId);
        free(state->lsp.client);
        state->lsp.client = NULL;
    }
}

// Checks if LSP is available
bool lsp_is_available(EditorState *state) {
    return state && state->lsp.client && (uintptr_t)state->lsp.client >= 0x1000 && state->lsp.client->initialized;
}


// Converts a file path to a URI in LSP format
char* lsp_get_uri_from_path(const char *path) {
    char absolute_path[PATH_MAX];
    if (realpath(path, absolute_path) == NULL) {
        // If realpath fails, use the original path
        strncpy(absolute_path, path, PATH_MAX - 1);
        absolute_path[PATH_MAX - 1] = '\0';
    }
    
    size_t path_len = strlen(absolute_path);
    char *uri = malloc(path_len * 3 + 8); // Space for encoding + "file://"
    if (!uri) return NULL;
    
    char *ptr = uri;
    strcpy(ptr, "file://");
    ptr += 7;
    
    // Encode special characters
    for (const char *p = absolute_path; *p; p++) {
        if (*p == ' ') {
            strcpy(ptr, "%20");
            ptr += 3;
        } else if (*p == '#') {
            strcpy(ptr, "%23");
            ptr += 3;
        } else if (*p == '%') {
            strcpy(ptr, "%25");
            ptr += 3;
        } else {
            *ptr++ = *p;
        }
    }
    
    *ptr = '\0';
    return uri;
}
// Initializes the LSP document state
void lsp_init_document_state(EditorState *state) {
    if (!state->lsp.document) {
        state->lsp.document = malloc(sizeof(LspDocumentState));
        memset(state->lsp.document, 0, sizeof(LspDocumentState));
    } else {
        // Free previous URI if it exists
        if (state->lsp.document->uri) {
            free(state->lsp.document->uri);
            state->lsp.document->uri = NULL;
        }
    }
    
    state->lsp.document->uri = lsp_get_uri_from_path(state->buffer.filename);
    state->lsp.document->version = 1;
    state->lsp.document->diagnostics = NULL;
    state->lsp.document->diagnostics_count = 0;
    state->lsp.document->needs_update = false;
}

void lsp_free_document_state(EditorState *state) {
    if (!state->lsp.document) return;
    
    if (state->lsp.document->uri) {
        free(state->lsp.document->uri);
        state->lsp.document->uri = NULL;
    }
    
    lsp_cleanup_diagnostics(state);
    
    free(state->lsp.document);
    state->lsp.document = NULL;
}

// Clears LSP diagnostics
void lsp_cleanup_diagnostics(EditorState *state) {
    if (!state->lsp.document || !state->lsp.document->diagnostics) return;
    
    for (int i = 0; i < state->lsp.document->diagnostics_count; i++) {
        free(state->lsp.document->diagnostics[i].message);
        free(state->lsp.document->diagnostics[i].code);
    }
    
    free(state->lsp.document->diagnostics);
    state->lsp.document->diagnostics = NULL;
    state->lsp.document->diagnostics_count = 0;
}

// Parses completion suggestions from LSP
void lsp_parse_completion(EditorState *state, const char *json_response) {
    LspMessage *msg = lsp_parse_message(json_response);
    if (!msg || !msg->result) {
        lsp_free_message(msg);
        return;
    }
    
    json_t *items = NULL;
    if (json_is_array(msg->result)) {
        items = msg->result;
    } else if (json_is_object(msg->result)) {
        items = json_object_get(msg->result, "items");
    }

    // FIX: Check if items exist and the array is not empty before proceeding
    if (!items || !json_is_array(items) || json_array_size(items) == 0) {
        lsp_free_message(msg);
        return; // No items, so do nothing and don't enter completion mode
    }
    
    // Only now, when we know we have suggestions, do we enter completion mode.
    if (state->input.completion_mode == COMPLETION_NONE) {
        state->input.completion_mode = COMPLETION_TEXT;
        state->input.selected_suggestion = 0;
        state->input.completion_scroll_top = 0;
    }
    
    size_t num_items = json_array_size(items);
    for (size_t i = 0; i < num_items; i++) {
        json_t *item = json_array_get(items, i);
        json_t *label = json_object_get(item, "label");
        json_t *detail = json_object_get(item, "detail");
        json_t *insert_text = json_object_get(item, "insertText");
        
        if (json_is_string(label)) {
            const char *label_str = json_string_value(label);
            const char *detail_str = json_is_string(detail) ? json_string_value(detail) : NULL;
            const char *insert_str = json_is_string(insert_text) ? json_string_value(insert_text) : NULL;
            
            add_suggestion(state, label_str, detail_str, insert_str);
        }
    }
    
    if (state->input.num_suggestions > 0 && !state->input.completion_win) {
        // Create completion window if it doesn't exist
        int win_height = min(10, state->input.num_suggestions);
        int win_width = 50; // Wider to show more information
        int start_y = state->cursor.line - state->view.top_line + 1;
        int start_x = state->cursor.col - state->view.left_col;
        
        if (start_y + win_height > getmaxy(stdscr)) {
            start_y = getmaxy(stdscr) - win_height;
        }
        
        if (start_x + win_width > getmaxx(stdscr)) {
            start_x = getmaxx(stdscr) - win_width;
        }
        
        state->input.completion_win = newwin(win_height, win_width, start_y, start_x);
        if (state->input.completion_win) {
            keypad(state->input.completion_win, TRUE);
        } else {
            A2_LOG(LOG_WARN, TAG_LSP, "Could not create LSP completion popup");
        }
    }
    
    lsp_free_message(msg);
}

void lsp_send_initialize(EditorState *state) {
    json_t *params = json_object();
    json_t *capabilities = json_object();
    json_t *workspace = json_object();
    json_t *textDocument = json_object();
    json_t *completion = json_object();
    json_t *completionItem = json_object();
    json_t *publishDiagnostics = json_object();
    json_t *diagnosticProvider = json_object();
    
    // --- Configuração de "capabilities" ---
    json_object_set_new(completionItem, "snippetSupport", json_false());
    json_object_set_new(completion, "completionItem", completionItem);
    json_object_set_new(publishDiagnostics, "relatedInformation", json_false());
    json_object_set_new(textDocument, "publishDiagnostics", publishDiagnostics);
    json_object_set_new(diagnosticProvider, "interFileDependencies", json_false());
    json_object_set_new(diagnosticProvider, "workspaceDiagnostics", json_false());
    json_object_set_new(textDocument, "diagnostic", diagnosticProvider);
    json_object_set_new(textDocument, "synchronization", json_object());
    json_object_set_new(textDocument, "completion", completion);
    json_object_set_new(textDocument, "hover", json_object());
    json_object_set_new(textDocument, "signatureHelp", json_object());
    json_object_set_new(textDocument, "references", json_object());
    json_object_set_new(textDocument, "definition", json_object());
    json_object_set_new(textDocument, "typeDefinition", json_object());
    json_object_set_new(textDocument, "implementation", json_object());
    json_object_set_new(textDocument, "documentSymbol", json_object());

    /* Declare code action capability so the server returns full CodeAction objects
     * (with edit/command fields) instead of the legacy Command-only format. */
    json_t *codeAction            = json_object();
    json_t *codeActionLiteral     = json_object();
    json_t *codeActionKindValueSet = json_array();
    json_array_append_new(codeActionKindValueSet, json_string(""));
    json_array_append_new(codeActionKindValueSet, json_string("quickfix"));
    json_array_append_new(codeActionKindValueSet, json_string("refactor"));
    json_t *codeActionKind = json_object();
    json_object_set_new(codeActionKind, "valueSet", codeActionKindValueSet);
    json_object_set_new(codeActionLiteral, "codeActionKind", codeActionKind);
    json_object_set_new(codeAction, "codeActionLiteralSupport", codeActionLiteral);
    json_object_set_new(textDocument, "codeAction", codeAction);

    json_object_set_new(capabilities, "workspace", workspace);
    json_object_set_new(capabilities, "textDocument", textDocument);
    
    // --- Início da Lógica Corrigida ---

    json_object_set_new(params, "processId", json_integer(getpid()));
    json_object_set_new(params, "capabilities", capabilities);

    char* project_root = find_project_root(state->buffer.filename);
    char root_path_buffer[PATH_MAX]; // Buffer para o fallback
    char* root_path_for_lsp = NULL;

    if (project_root) {
        root_path_for_lsp = project_root;
    } else {
        // Fallback: se não encontrar, usa o diretório de trabalho atual
        if (getcwd(root_path_buffer, sizeof(root_path_buffer)) != NULL) {
            root_path_for_lsp = root_path_buffer;
        }
    }

    if (root_path_for_lsp) {
        char *uri = lsp_get_uri_from_path(root_path_for_lsp);
        if (uri) {
            json_object_set_new(params, "rootUri", json_string(uri));
            free(uri);
        }
    } else {
       json_object_set_new(params, "rootUri", json_string("file:///tmp"));
    }

    json_t *initOptions = json_object();
    if (strcmp(state->lsp.client->languageId, "c") == 0 || strcmp(state->lsp.client->languageId, "cpp") == 0) {
        if (root_path_for_lsp) {
            json_object_set_new(initOptions, "compilationDatabasePath", json_string(root_path_for_lsp));
        }
    } else if (strcmp(state->lsp.client->languageId, "python") == 0) {
        json_t *pylsp_plugins = json_object();
        json_t *ruff_plugin = json_object();
        json_object_set_new(ruff_plugin, "enabled", json_true());
        json_object_set_new(pylsp_plugins, "ruff", ruff_plugin);
        json_t *pycodestyle_plugin = json_object();
        json_object_set_new(pycodestyle_plugin, "enabled", json_true());
        json_object_set_new(pylsp_plugins, "pycodestyle", pycodestyle_plugin);
        json_t *pyflakes_plugin = json_object();
        json_object_set_new(pyflakes_plugin, "enabled", json_true());
        json_object_set_new(pylsp_plugins, "pyflakes", pyflakes_plugin);
        json_object_set_new(initOptions, "plugins", pylsp_plugins);
    }
    
    if (json_object_size(initOptions) > 0) {
        json_object_set_new(params, "initializationOptions", initOptions);
    } else {
        json_decref(initOptions);
    }
            
    LspMessage *msg = lsp_create_message();
    msg->id = strdup("1");
    msg->method = strdup("initialize");
    msg->params = params;
    char *json_str = lsp_serialize_message(msg);
    
    A2_LOG(LOG_DEBUG, TAG_LSP, "Sending initialization message:\n%s", json_str);
    
    // Add Content-Length header as per LSP protocol
    char header[100];
    size_t content_length = strlen(json_str);
    snprintf(header, sizeof(header), "Content-Length: %zu\r\n\r\n", content_length);
    
    // Send header followed by JSON content
    if (!a2_write_all(state->lsp.client->stdin_fd, header, strlen(header))) {
        A2_LOG(LOG_ERROR, TAG_LSP, "Failed to send LSP initialize header: %s", strerror(errno));
    } else if (!a2_write_all(state->lsp.client->stdin_fd, json_str, content_length)) {
        A2_LOG(LOG_ERROR, TAG_LSP, "Failed to send LSP message body: %s", strerror(errno));
    }

    if (project_root) {
        free(project_root);
    }
    
    // lsp_send_message(state, json_str); // This call is redundant and was removed.
    free(json_str);
    lsp_free_message(msg);
}


void lsp_send_message(EditorState *state, const char *json_message) {
    if (!lsp_is_available(state) || !json_message) return;
    
    char header[100];
    size_t content_length = strlen(json_message);
    snprintf(header, sizeof(header), "Content-Length: %zu\r\n\r\n", content_length);
    
    lsp_log("Sending header: %s", header);
    lsp_log("Sending message: %s\n", json_message);
    
    if (!a2_write_all(state->lsp.client->stdin_fd, header, strlen(header))) {
        A2_LOG(LOG_ERROR, TAG_LSP, "Failed to send LSP message header: %s", strerror(errno));
        return;
    }
    if (!a2_write_all(state->lsp.client->stdin_fd, json_message, content_length)) {
        A2_LOG(LOG_ERROR, TAG_LSP, "Failed to send LSP message body: %s", strerror(errno));
    }
}

void lsp_send_did_change(EditorState *state) {
    if (!lsp_is_available(state)) return;
    
    // Build the file content in a simpler way
    size_t total_length = 0;
    for (int i = 0; i < state->buffer.num_lines; i++) {
        if (state->buffer.lines[i]) {
            total_length += strlen(state->buffer.lines[i]) + 1; // +1 for newline
        }
    }
    
    char *content = malloc(total_length + 1);
    if (!content) return;
    
    content[0] = '\0';
    for (int i = 0; i < state->buffer.num_lines; i++) {
        if (state->buffer.lines[i]) {
            strcat(content, state->buffer.lines[i]);
            strcat(content, "\n");
        }
    }
    
    // Escape content for JSON
    char *escaped_content = json_escape_string(content);
    free(content);
    
    if (!escaped_content) {
        lsp_log("Failed to escape content\n");
        return;
    }
    
    // Create didChange message
    char *uri = lsp_get_uri_from_path(state->buffer.filename);
    char *change_msg_format = "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"%s\",\"version\":%d},\"contentChanges\":[{\"text\":\"%s\"}]}}";
    
    size_t needed_size = snprintf(NULL, 0, change_msg_format, uri, state->lsp.document->version, escaped_content) + 1;
    char *change_buf = malloc(needed_size);
    if (!change_buf) {
        lsp_log("Failed to allocate buffer for didChange\n");
        free(uri);
        free(escaped_content);
        return;
    }
    snprintf(change_buf, needed_size, change_msg_format, uri, 
             state->lsp.document->version, escaped_content);
    
    lsp_log("Sending didChange: %s\n", change_buf);
    
    lsp_send_message(state, change_buf);
    
    free(change_buf);
    free(uri);
    free(escaped_content);
    state->lsp.document->version++;
    state->lsp.document->needs_update = false;
}

bool lsp_process_alive(EditorState *state) {
    if (!state->lsp.client) return false;
    
    int status;
    pid_t result = waitpid(state->lsp.client->server_pid, &status, WNOHANG);
    
    if (result == 0) {
        return true; // Process is still running
    } else {
        return false; // Process finished
    }
}


bool lsp_is_ready(EditorState *state) {
    return state->lsp.client != NULL && 
           state->lsp.client->initialized && 
           state->lsp.document != NULL;
}

void lsp_process_messages(EditorState *state) {
    if (!state || !state->lsp.client || state->lsp.client->stdout_fd < 0) return;
    
    fd_set readfds;
    struct timeval tv = {0, 10000}; // 10ms timeout
    
    FD_ZERO(&readfds);
    FD_SET(state->lsp.client->stdout_fd, &readfds);
    
    int retval = select(state->lsp.client->stdout_fd + 1, &readfds, NULL, NULL, &tv);
    if (retval <= 0) return;
    
    char buffer[4096];
    ssize_t bytes_read = read(state->lsp.client->stdout_fd, buffer, sizeof(buffer) - 1);
    
    time_t now = time(NULL);
    if (state->lsp.client && !state->lsp.client->initialized && 
        now - state->lsp.init_time > 5) {
        if (state->lsp.init_retries < 3) {
            lsp_log("LSP initialization timeout, retrying...\n");
            lsp_send_initialize(state);
            state->lsp.init_time = now;
            state->lsp.init_retries++;
        } else {
            lsp_log("LSP initialization failed after multiple retries\n");
            lsp_shutdown(state);
        }
    }
    
    if (bytes_read > 0) {
        buffer[bytes_read] = '\0';
        lsp_log("Raw data received: %s\n", buffer);
        lsp_process_received_data(state, buffer, bytes_read);
    }
}

void lsp_process_received_data(EditorState *state, const char *buffer, size_t buffer_len) {
    if (!state || (!buffer && buffer_len > 0)) return;
    LspReceiveBuffer *rx = lsp_get_receive_buffer(state);
    if (!rx) {
        lsp_log("Failed to allocate LSP receive state\n");
        return;
    }

    if (buffer_len > SIZE_MAX - rx->length - 1) {
        lsp_log("LSP receive buffer size overflow\n");
        return;
    }
    size_t required_capacity = rx->length + buffer_len + 1;
    if (required_capacity > rx->capacity) {
        size_t new_capacity = rx->capacity == 0 ? 32768 : rx->capacity;
        while (new_capacity < required_capacity) {
            if (new_capacity > SIZE_MAX / 2) {
                new_capacity = required_capacity;
                break;
            }
            new_capacity *= 2;
        }
        char *new_buffer = realloc(rx->data, new_capacity);
        if (!new_buffer) {
            lsp_log("Failed to reallocate LSP message buffer\n");
            return;
        }
        rx->data = new_buffer;
        rx->capacity = new_capacity;
    }

    if (buffer_len > 0) memcpy(rx->data + rx->length, buffer, buffer_len);
    rx->length += buffer_len;
    rx->data[rx->length] = '\0';

    // Process complete messages
    char *ptr = rx->data;
    while (ptr < rx->data + rx->length) {
        char *content_length_start = strstr(ptr, "Content-Length:");
        if (!content_length_start) break;
        
        char *header_end = strstr(content_length_start, "\r\n\r\n");
        if (!header_end) break;
        
        char *length_end = NULL;
        errno = 0;
        long content_length = strtol(content_length_start + 15, &length_end, 10);
        if (errno || length_end == content_length_start + 15 || content_length <= 0) {
             ptr = header_end + 4;
             continue;
        }
        char *json_start = header_end + 4;
        
        if ((size_t)(rx->data + rx->length - json_start) < (size_t)content_length) break;
        
        // Allocate memory for the JSON message
        char *json_message = malloc(content_length + 1);
        if (!json_message) {
            lsp_log("Failed to allocate buffer for JSON message\n");
            ptr = json_start + content_length; // Skip this message
            continue;
        }
        memcpy(json_message, json_start, content_length);
        json_message[content_length] = '\0';
        
        lsp_log("Processing JSON message: %s\n", json_message);
        
        LspMessage *msg = lsp_parse_message(json_message);
        if (msg) {
            if (msg->method && strstr(msg->method, "textDocument/publishDiagnostics")) {
                lsp_parse_diagnostics(state, json_message);
            } else if (msg->id && strcmp(msg->id, "1") == 0) {
                if (msg->result && !msg->error &&
                    !state->lsp.client->initialized) {
                    state->lsp.client->initialized = true;
                    lsp_send_message(state,
                        "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
                    lsp_did_open(state);
                } else if (msg->error) {
                    lsp_log("LSP initialize request failed\n");
                }
            } else if (msg->id && strcmp(msg->id, "3") == 0 && msg->result) { // Resposta do autocompletar
                lsp_log("Completion response received\n");
                lsp_parse_completion(state, json_message);
            } else if (msg->id && strcmp(msg->id, "2") == 0 && msg->result) { // Resposta do "ir para definição"
                lsp_log("Definition response received\n");
                lsp_handle_definition_response(state, msg->result);
            } else if (msg->id && strcmp(msg->id, "4") == 0 && msg->result) { // Resposta do "documentSymbol"
                lsp_log("Document symbols received\n");
                json_t *symbols_array = msg->result;
                if (json_is_array(symbols_array)) {
                    state->lsp.num_symbols = json_array_size(symbols_array);
                    state->lsp.symbols = malloc(sizeof(LspSymbol) * state->lsp.num_symbols);
                    for (int i = 0; i < state->lsp.num_symbols; i++) {
                        json_t *symbol_obj = json_array_get(symbols_array, i);
                        const char *name = json_string_value(json_object_get(symbol_obj, "name"));
                        int kind = json_integer_value(json_object_get(symbol_obj, "kind"));
                        json_t *location = json_object_get(symbol_obj, "location");
                        if (!location) location = symbol_obj; // Alguns LSPs aninham de forma diferente
                        json_t *range = json_object_get(location, "range");
                        json_t *start = json_object_get(range, "start");
                        int line = json_integer_value(json_object_get(start, "line"));

                        state->lsp.symbols[i].name = strdup(name ? name : "unknown");
                        state->lsp.symbols[i].kind = kind;
                        state->lsp.symbols[i].line = line;
                    }
                }
            } else if (msg->id && strcmp(msg->id, "5") == 0) {
                /* Code action response — result may be null/empty if no actions are available */
                lsp_log("Code action response received\n");
                lsp_handle_code_action_response(state, msg->result);
            }
            lsp_free_message(msg);
        }
        
        free(json_message); // Free the message memory
        
        ptr = json_start + content_length;
    }
    
    if (ptr > rx->data) {
        size_t consumed = (size_t)(ptr - rx->data);
        size_t remaining = rx->length - consumed;
        memmove(rx->data, ptr, remaining);
        rx->length = remaining;
        rx->data[rx->length] = '\0';
    }
}

void lsp_log(const char *format, ...) {
    char* log_filename = get_cache_filename("editor_lsp.log");
    if (!log_filename) return;

    FILE *log_file = fopen(log_filename, "a");
    free(log_filename);

    if (log_file) {
        va_list args;
        va_start(args, format);
        vfprintf(log_file, format, args);
        va_end(args);
        fclose(log_file);
    }
}

void lsp_draw_diagnostics(WINDOW *win, EditorState *state) {
    if (!state->lsp.document || state->lsp.document->diagnostics_count == 0) {
        return;
    }
    
    for (int i = 0; i < state->lsp.document->diagnostics_count; i++) {
        LspDiagnostic *diag = &state->lsp.document->diagnostics[i];
        
        // Check if the diagnostic is in the visible area
        if (diag->range.start.line >= state->view.top_line && 
            diag->range.start.line < state->view.top_line + getmaxy(win) - 2) {
            
            int y = diag->range.start.line - state->view.top_line;
            int start_x = diag->range.start.character - state->view.left_col;
            int end_x = diag->range.end.character - state->view.left_col;
            
            // Adjust coordinates to be inside the visible window
            if (start_x < 0) start_x = 0;
            if (end_x > getmaxx(win)) end_x = getmaxx(win);
            
            if (start_x < end_x && y >= 0 && y < getmaxy(win)) {
                // Choose color based on severity
                int color_pair;
                switch (diag->severity) {
                    case LSP_SEVERITY_ERROR: color_pair = 11; break; // Red
                    case LSP_SEVERITY_WARNING: color_pair = 3; break; // Yellow
                    case LSP_SEVERITY_INFO: color_pair = 6; break; // Cyan
                    case LSP_SEVERITY_HINT: color_pair = 4; break; // Green
                    default: color_pair = 8; break; // White
                }
                
                // Draw brackets and underline the diagnostic range
                wattron(win, COLOR_PAIR(color_pair));
                if (start_x >= 1) {
                    mvwaddch(win, y, start_x - 1, '[');
                }
                wattroff(win, COLOR_PAIR(color_pair));

                mvwchgat(win, y, start_x, end_x - start_x, A_UNDERLINE, color_pair, NULL);

                wattron(win, COLOR_PAIR(color_pair));
                if (end_x < getmaxx(win)) {
                    mvwaddch(win, y, end_x, ']');
                }
                wattroff(win, COLOR_PAIR(color_pair));
                
                // Show message in status if the cursor is on the line
                if (state->cursor.line == diag->range.start.line) {
                    editor_set_status_msg(state, "[%s] %s", 
                            diag->code, diag->message);
                }
            }
        }
    }
}

void lsp_send_completion_request(EditorState *state) {
    if (!lsp_is_available(state)) return;

    LspMessage *msg = lsp_create_message();
    msg->id = strdup("3"); // ID para respostas de autocompletar
    msg->method = strdup("textDocument/completion");

    json_t *params = json_object();
    
    json_t *textDocument = json_object();
    json_object_set_new(textDocument, "uri", json_string(state->lsp.document->uri));
    json_object_set_new(params, "textDocument", textDocument);

    json_t *position = json_object();
    json_object_set_new(position, "line", json_integer(state->cursor.line));
    json_object_set_new(position, "character", json_integer(state->cursor.col));
    json_object_set_new(params, "position", position);
    
    msg->params = params;

    char *json_str = lsp_serialize_message(msg);
    lsp_send_message(state, json_str);

    free(json_str);
    lsp_free_message(msg);
}

void lsp_check_and_process_messages(EditorState *state) {
    if (!state || !state->lsp.client || state->lsp.client->stdout_fd < 0) return;

    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(state->lsp.client->stdout_fd, &readfds);

    struct timeval timeout;
    timeout.tv_sec = 0;
    timeout.tv_usec = 0; // Timeout zero para não bloquear

    int activity = select(state->lsp.client->stdout_fd + 1, &readfds, NULL, NULL, &timeout);

    if (activity > 0 && FD_ISSET(state->lsp.client->stdout_fd, &readfds)) {
        char buffer[4096];
        ssize_t bytes_lidos = read(state->lsp.client->stdout_fd, buffer, sizeof(buffer) - 1);
        if (bytes_lidos > 0) {
            buffer[bytes_lidos] = '\0';
            lsp_process_received_data(state, buffer, bytes_lidos);
        }
    }
}


void lsp_handle_definition_response(EditorState *state, json_t *result) {
    if (!state) return;
    if (!json_is_array(result) || json_array_size(result) == 0) {
        editor_set_status_msg(state, "Definition not found.");
        return;
    }

    json_t *location = json_array_get(result, 0);
    if (!json_is_object(location)) {
        editor_set_status_msg(state, "Definition response is malformed.");
        return;
    }
    json_t *uri_json = json_object_get(location, "uri");
    if (!json_is_string(uri_json)) uri_json = json_object_get(location, "targetUri");
    json_t *range = json_object_get(location, "range");
    if (!json_is_object(range)) range = json_object_get(location, "targetSelectionRange");
    json_t *start = json_is_object(range) ? json_object_get(range, "start") : NULL;
    json_t *line_json = json_is_object(start) ? json_object_get(start, "line") : NULL;
    json_t *character_json = json_is_object(start) ? json_object_get(start, "character") : NULL;
    if (!json_is_string(uri_json) || !json_is_integer(line_json) ||
        !json_is_integer(character_json) || json_integer_value(line_json) < 0 ||
        json_integer_value(line_json) > INT_MAX ||
        json_integer_value(character_json) < 0 ||
        json_integer_value(character_json) > INT_MAX) {
        editor_set_status_msg(state, "Definition response is malformed.");
        return;
    }
    char *path = lsp_path_from_uri(json_string_value(uri_json));
    if (!path) {
        editor_set_status_msg(state, "Could not resolve definition path.");
        return;
    }
    if (strlen(path) >= sizeof(state->buffer.filename)) {
        free(path);
        editor_set_status_msg(state, "Definition path is too long.");
        return;
    }
    int line = (int)json_integer_value(line_json);
    int character = (int)json_integer_value(character_json);

    // Checa se o arquivo já está aberto em alguma janela
    for (int i = 0; i < ACTIVE_WS->num_windows; i++) {
        EditorWindow *jw = ACTIVE_WS->windows[i];
        if (jw->type == WINDOW_TYPE_EDITOR && strcmp(jw->state->buffer.filename, path) == 0) {
            ACTIVE_WS->active_window_idx = i;
            EditorState *target = jw->state;
            target->cursor.line = line < target->buffer.num_lines ? line : target->buffer.num_lines - 1;
            target->cursor.col = target->cursor.line >= 0
                ? get_byte_col_from_lsp(target->buffer.lines[target->cursor.line], character) : 0;
            editor_set_status_msg(jw->state, "Jumped to definition.");
            free(path);
            return;
        }
    }

    // Se não, abre no editor atual
    load_file(state, path);
    free(path);
    state->cursor.line = line < state->buffer.num_lines ? line : state->buffer.num_lines - 1;
    state->cursor.col = state->cursor.line >= 0
        ? get_byte_col_from_lsp(state->buffer.lines[state->cursor.line], character) : 0;
    editor_set_status_msg(state, "Jumped to definition.");
}

void lsp_request_document_symbols(EditorState *state) {
    if (!lsp_is_available(state)) return;

    // Limpa o cache de símbolos antigo
    if (state->lsp.symbols) {
        for (int i = 0; i < state->lsp.num_symbols; i++) {
            free(state->lsp.symbols[i].name);
        }
        free(state->lsp.symbols);
        state->lsp.symbols = NULL;
        state->lsp.num_symbols = 0;
    }

    LspMessage *msg = lsp_create_message();
    msg->id = strdup("4"); // Um novo ID para esta requisição
    msg->method = strdup("textDocument/documentSymbol");

    json_t *params = json_object();
    json_t *textDocument = json_object();
    json_object_set_new(textDocument, "uri", json_string(state->lsp.document->uri));
    json_object_set_new(params, "textDocument", textDocument);
    
    msg->params = params;

    char *json_str = lsp_serialize_message(msg);
    lsp_send_message(state, json_str);

    free(json_str);
    lsp_free_message(msg);
}

/* =========================================================
 * Code Actions
 * ========================================================= */

void lsp_free_code_actions(EditorState *state) {
    if (!state->lsp.code_actions) return;
    for (int i = 0; i < state->lsp.code_actions_count; i++) {
        free(state->lsp.code_actions[i].title);
        free(state->lsp.code_actions[i].kind);
        if (state->lsp.code_actions[i].edit)    json_decref(state->lsp.code_actions[i].edit);
        if (state->lsp.code_actions[i].command) json_decref(state->lsp.code_actions[i].command);
    }
    free(state->lsp.code_actions);
    state->lsp.code_actions              = NULL;
    state->lsp.code_actions_count        = 0;
    state->lsp.code_action_popup_visible = false;
}

void lsp_request_code_actions(EditorState *state) {
    if (!lsp_is_available(state)) {
        editor_set_status_msg(state, "LSP not available");
        return;
    }

    /* Free any previously cached actions */
    lsp_free_code_actions(state);

    LspMessage *msg = lsp_create_message();
    msg->id     = strdup("5");
    msg->method = strdup("textDocument/codeAction");

    json_t *params      = json_object();
    json_t *textDoc     = json_object();
    json_t *range       = json_object();
    json_t *rangeStart  = json_object();
    json_t *rangeEnd    = json_object();
    json_t *context     = json_object();
    json_t *diag_array  = json_array();

    json_object_set_new(textDoc, "uri", json_string(state->lsp.document->uri));
    json_object_set_new(params, "textDocument", textDoc);

    /* range = current cursor position (point, not a selection) */
    json_object_set_new(rangeStart, "line",      json_integer(state->cursor.line));
    int cursor_character = 0;
    if (state->cursor.line >= 0 && state->cursor.line < state->buffer.num_lines)
        cursor_character = get_character_col_from_byte(
            state->buffer.lines[state->cursor.line], state->cursor.col);
    json_object_set_new(rangeStart, "character", json_integer(cursor_character));
    json_object_set_new(rangeEnd,   "line",      json_integer(state->cursor.line));
    json_object_set_new(rangeEnd,   "character", json_integer(cursor_character));
    json_object_set_new(range, "start", rangeStart);
    json_object_set_new(range, "end",   rangeEnd);
    json_object_set_new(params, "range", range);

    /* Include the diagnostic under the cursor in the context so the server
     * can return specific quick-fixes for that error/warning. */
    LspDiagnostic *diag = get_diagnostic_under_cursor(state);
    if (diag) {
        json_t *d   = json_object();
        json_t *dr  = json_object();
        json_t *drs = json_object();
        json_t *dre = json_object();
        json_object_set_new(drs, "line",      json_integer(diag->range.start.line));
        json_object_set_new(drs, "character", json_integer(diag->range.start.character));
        json_object_set_new(dre, "line",      json_integer(diag->range.end.line));
        json_object_set_new(dre, "character", json_integer(diag->range.end.character));
        json_object_set_new(dr, "start", drs);
        json_object_set_new(dr, "end",   dre);
        json_object_set_new(d, "range",    dr);
        json_object_set_new(d, "message",  json_string(diag->message ? diag->message : ""));
        json_object_set_new(d, "severity", json_integer(diag->severity));
                             json_array_append_new(diag_array, d);
    }

    json_object_set_new(context, "diagnostics", diag_array);
    json_object_set_new(context, "triggerKind", json_integer(1)); /* 1 = Invoked */
    json_object_set_new(params, "context", context);

    msg->params = params;

       char *json_str = lsp_serialize_message(msg);
    lsp_send_message(state, json_str);
    free(json_str);
    lsp_free_message(msg);

    editor_set_status_msg(state, "Requesting code actions...");
}

void lsp_handle_code_action_response(EditorState *state, json_t *result) {
    lsp_free_code_actions(state);

    if (!result || !json_is_array(result) || json_array_size(result) == 0) {
        editor_set_status_msg(state, "No code actions available here.");
        return;
    }

    size_t n = json_array_size(result);
    state->lsp.code_actions = calloc(n, sizeof(LspCodeAction));
    if (!state->lsp.code_actions) return;
    state->lsp.code_actions_count = 0;

    for (size_t i = 0; i < n; i++) {
        json_t *item    = json_array_get(result, i);
        if (!json_is_object(item)) continue;

        json_t *title_j = json_object_get(item, "title");
        json_t *kind_j  = json_object_get(item, "kind");
        json_t *edit_j  = json_object_get(item, "edit");
        json_t *cmd_j   = json_object_get(item, "command");

        if (!json_is_string(title_j)) continue; /* skip malformed entries */

        LspCodeAction *a = &state->lsp.code_actions[state->lsp.code_actions_count++];
        a->title   = strdup(json_string_value(title_j));
        a->kind    = json_is_string(kind_j) ? strdup(json_string_value(kind_j)) : NULL;
        a->edit    = edit_j ? (json_incref(edit_j), edit_j) : NULL;
        a->command = cmd_j  ? (json_incref(cmd_j),  cmd_j)  : NULL;
    }

    if (state->lsp.code_actions_count == 0) {
        editor_set_status_msg(state, "No applicable code actions.");
        lsp_free_code_actions(state);
        return;
    }

    state->lsp.code_action_popup_visible = true;
    state->lsp.code_action_selected      = 0;
    state->buffer.is_dirty = true;
    editor_set_status_msg(state,
        "%d code action(s) — j/k to navigate, Enter to apply, Esc to cancel.",
        state->lsp.code_actions_count);
}

void lsp_apply_code_action(EditorState *state, int index) {
    if (!state) return;
    if (index < 0 || index >= state->lsp.code_actions_count) return;
    LspCodeAction *action = &state->lsp.code_actions[index];

    if (!action->edit) {
        editor_set_status_msg(state, "Action '%s': no text edit to apply.",
                              action->title ? action->title : "(untitled)");
        state->lsp.code_action_popup_visible = false;
        return;
    }

    /* Resolve to the array of TextEdits for the current file.
     * The LSP protocol has two formats:
     *   edit.changes          — map { URI: [TextEdit] }
     *   edit.documentChanges  — array of TextDocumentEdit (LSP 3.13+)
     */
    json_t *edits = NULL;

    json_t *changes = json_object_get(action->edit, "changes");
    if (changes && json_is_object(changes)) {
        char *cur_uri = lsp_get_uri_from_path(state->buffer.filename);
        if (cur_uri) {
            edits = json_object_get(changes, cur_uri);
            free(cur_uri);
        }
    } else {
        json_t *doc_changes = json_object_get(action->edit, "documentChanges");
        if (doc_changes && json_is_array(doc_changes)) {
            for (size_t i = 0; i < json_array_size(doc_changes); i++) {
                json_t *dc  = json_array_get(doc_changes, i);
                json_t *td  = json_object_get(dc, "textDocument");
                const char *uri = td ? json_string_value(json_object_get(td, "uri")) : NULL;
                if (!uri) continue;
                char *cur_uri = lsp_get_uri_from_path(state->buffer.filename);
                bool match = cur_uri && strcmp(uri, cur_uri) == 0;
                free(cur_uri);
                if (match) { edits = json_object_get(dc, "edits"); break; }
            }
        }
    }

    if (!edits || !json_is_array(edits)) {
        editor_set_status_msg(state,
            "No edits for current file in action '%s'.",
            action->title ? action->title : "(untitled)");
        state->lsp.code_action_popup_visible = false;
        return;
    }

    bool changed = false;
    size_t num_edits = json_array_size(edits);
    for (int ei = (int)num_edits - 1; ei >= 0; ei--) {
        json_t *edit = json_array_get(edits, (size_t)ei);
        json_t *range = json_is_object(edit) ? json_object_get(edit, "range") : NULL;
        json_t *new_text = json_is_object(edit) ? json_object_get(edit, "newText") : NULL;
        json_t *start = json_is_object(range) ? json_object_get(range, "start") : NULL;
        json_t *end = json_is_object(range) ? json_object_get(range, "end") : NULL;
        json_t *start_line = json_is_object(start) ? json_object_get(start, "line") : NULL;
        json_t *start_char = json_is_object(start) ? json_object_get(start, "character") : NULL;
        json_t *end_line = json_is_object(end) ? json_object_get(end, "line") : NULL;
        json_t *end_char = json_is_object(end) ? json_object_get(end, "character") : NULL;
        if (!json_is_integer(start_line) || !json_is_integer(start_char) ||
            !json_is_integer(end_line) || !json_is_integer(end_char) ||
            !json_is_string(new_text)) continue;

        json_int_t sl_value = json_integer_value(start_line);
        json_int_t sc_value = json_integer_value(start_char);
        json_int_t el_value = json_integer_value(end_line);
        json_int_t ec_value = json_integer_value(end_char);
        if (sl_value < 0 || sl_value >= state->buffer.num_lines ||
            el_value < sl_value || el_value >= state->buffer.num_lines ||
            sc_value < 0 || sc_value > INT_MAX ||
            ec_value < 0 || ec_value > INT_MAX) continue;

        int sl = (int)sl_value;
        int el = (int)el_value;
        char *start_text = state->buffer.lines[sl];
        char *end_text = state->buffer.lines[el];
        if (!start_text || !end_text) continue;

        int sc = get_byte_col_from_lsp(start_text, (int)sc_value);
        int ec = get_byte_col_from_lsp(end_text, (int)ec_value);
        if (sl == el && ec < sc) continue;

        const char *text = json_string_value(new_text);
        size_t text_len = strlen(text);
        size_t replacement_count = 1;
        for (size_t i = 0; i < text_len; i++)
            if (text[i] == '\n') replacement_count++;

        int removed_count = el - sl + 1;
        if (replacement_count > (size_t)(MAX_LINES - (state->buffer.num_lines - removed_count))) {
            editor_set_status_msg(state, "Code action exceeds the maximum number of lines.");
            continue;
        }

        char **replacement = calloc(replacement_count, sizeof(*replacement));
        if (!replacement) {
            editor_set_status_msg(state, "Could not allocate memory for code action.");
            continue;
        }

        const char *segment = text;
        const char *newline = NULL;
        bool allocation_failed = false;
        for (size_t ri = 0; ri < replacement_count; ri++) {
            newline = strchr(segment, '\n');
            const char *segment_end = newline ? newline : text + text_len;
            if (segment_end > segment && segment_end[-1] == '\r') segment_end--;
            size_t segment_len = (size_t)(segment_end - segment);
            size_t prefix_len = ri == 0 ? (size_t)sc : 0;
            size_t suffix_len = ri + 1 == replacement_count
                ? strlen(end_text + ec) : 0;
            if (prefix_len > SIZE_MAX - segment_len ||
                prefix_len + segment_len > SIZE_MAX - suffix_len - 1) {
                allocation_failed = true;
                break;
            }
            size_t line_len = prefix_len + segment_len + suffix_len;
            replacement[ri] = malloc(line_len + 1);
            if (!replacement[ri]) {
                allocation_failed = true;
                break;
            }
            memcpy(replacement[ri], start_text, prefix_len);
            memcpy(replacement[ri] + prefix_len, segment, segment_len);
            if (suffix_len)
                memcpy(replacement[ri] + prefix_len + segment_len, end_text + ec, suffix_len);
            replacement[ri][line_len] = '\0';
            segment = newline ? newline + 1 : text + text_len;
        }
        if (allocation_failed) {
            for (size_t ri = 0; ri < replacement_count; ri++) free(replacement[ri]);
            free(replacement);
            editor_set_status_msg(state, "Could not allocate memory for code action.");
            continue;
        }

        int tail_start = el + 1;
        int tail_count = state->buffer.num_lines - tail_start;
        for (int li = sl; li <= el; li++) free(state->buffer.lines[li]);
        memmove(&state->buffer.lines[sl + replacement_count],
                &state->buffer.lines[tail_start],
                (size_t)tail_count * sizeof(state->buffer.lines[0]));
        for (size_t ri = 0; ri < replacement_count; ri++)
            state->buffer.lines[sl + ri] = replacement[ri];
        state->buffer.num_lines = state->buffer.num_lines - removed_count + (int)replacement_count;
        free(replacement);
        changed = true;
    }

    state->lsp.code_action_popup_visible = false;
    if (!changed) {
        editor_set_status_msg(state, "No applicable edits in action '%s'.",
                              action->title ? action->title : "(untitled)");
        return;
    }
    state->buffer.modified = true;
    state->buffer.is_dirty = true;
    lsp_did_change(state);
    editor_set_status_msg(state, "Applied: %s",
                          action->title ? action->title : "(untitled)");
}
