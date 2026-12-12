#include "a2_plugin_api.h"
#include "process_exec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <libgen.h>

static const A2PluginAPI *g_api = NULL;
static bool g_auto_format_enabled = true;

A2_PLUGIN_DEFINE_INFO(
    "Code Formatter",
    "lucasplaygaemes",
    "1.0.0",
    "Code auto-formatter supporting clang-format, gofmt, prettier, black, and rustfmt"
);

static bool is_tool_installed(const char *tool_name) {
    return run_check_tool(tool_name);
}

static void format_current_buffer(EditorState *state) {
    if (!state || !state->buffer.filename[0]) {
        g_api->set_status_msg(state, "Formatter: No active file to format.");
        return;
    }

    char *filename = state->buffer.filename;
    if (strcmp(filename, "[No Name]") == 0 || access(filename, F_OK) != 0) {
        g_api->set_status_msg(state, "Formatter: Save the file before formatting.");
        return;
    }

    char *ext = strrchr(filename, '.');
    if (!ext) {
        g_api->set_status_msg(state, "Formatter: Unknown file type (no extension).");
        return;
    }

    char *formatter_argv[5] = {NULL};
    char tool_name[64] = {0};

    if (strcmp(ext, ".c") == 0 || strcmp(ext, ".h") == 0 ||
        strcmp(ext, ".cpp") == 0 || strcmp(ext, ".hpp") == 0 ||
        strcmp(ext, ".cc") == 0 || strcmp(ext, ".cxx") == 0) {
        if (is_tool_installed("clang-format")) {
            strncpy(tool_name, "clang-format", sizeof(tool_name) - 1);
            formatter_argv[0] = "clang-format";
            formatter_argv[1] = "-i";
            formatter_argv[2] = filename;
        }
    } else if (strcmp(ext, ".go") == 0) {
        if (is_tool_installed("gofmt")) {
            strncpy(tool_name, "gofmt", sizeof(tool_name) - 1);
            formatter_argv[0] = "gofmt";
            formatter_argv[1] = "-w";
            formatter_argv[2] = filename;
        }
    } else if (strcmp(ext, ".py") == 0) {
        if (is_tool_installed("black")) {
            strncpy(tool_name, "black", sizeof(tool_name) - 1);
            formatter_argv[0] = "black";
            formatter_argv[1] = "-q";
            formatter_argv[2] = filename;
        } else if (is_tool_installed("autopep8")) {
            strncpy(tool_name, "autopep8", sizeof(tool_name) - 1);
            formatter_argv[0] = "autopep8";
            formatter_argv[1] = "--in-place";
            formatter_argv[2] = filename;
        }
    } else if (strcmp(ext, ".rs") == 0) {
        if (is_tool_installed("rustfmt")) {
            strncpy(tool_name, "rustfmt", sizeof(tool_name) - 1);
            formatter_argv[0] = "rustfmt";
            formatter_argv[1] = filename;
        }
    } else if (strcmp(ext, ".js") == 0 || strcmp(ext, ".jsx") == 0 ||
               strcmp(ext, ".ts") == 0 || strcmp(ext, ".tsx") == 0 ||
               strcmp(ext, ".json") == 0 || strcmp(ext, ".md") == 0 ||
               strcmp(ext, ".html") == 0 || strcmp(ext, ".css") == 0) {
        if (is_tool_installed("prettier")) {
            strncpy(tool_name, "prettier", sizeof(tool_name) - 1);
            formatter_argv[0] = "prettier";
            formatter_argv[1] = "--write";
            formatter_argv[2] = filename;
        } else if (is_tool_installed("npx")) {
            strncpy(tool_name, "npx prettier", sizeof(tool_name) - 1);
            formatter_argv[0] = "npx";
            formatter_argv[1] = "prettier";
            formatter_argv[2] = "--write";
            formatter_argv[3] = filename;
        } else if (is_tool_installed("clang-format")) {
            strncpy(tool_name, "clang-format", sizeof(tool_name) - 1);
            formatter_argv[0] = "clang-format";
            formatter_argv[1] = "-i";
            formatter_argv[2] = filename;
        }
    }

    if (!formatter_argv[0]) {
        g_api->set_status_msg(state, "Formatter: No installed formatter found for extension '%s'", ext);
        return;
    }

    int result = run_argv(formatter_argv);
    if (result == 0) {
        g_api->reload_file(state);
        char fname_copy[PATH_MAX];
        snprintf(fname_copy, sizeof(fname_copy), "%s", filename);
        g_api->set_status_msg(state, "Formatter: Formatted %s using %s", basename(fname_copy), tool_name);
    } else {
        g_api->set_status_msg(state, "Formatter: %s failed on %s", tool_name, filename);
    }
}

static void cmd_format(EditorState *state, const char *args) {
    (void)args;
    format_current_buffer(state);
}

static void cmd_format_toggle(EditorState *state, const char *args) {
    (void)args;
    g_auto_format_enabled = !g_auto_format_enabled;
    g_api->set_status_msg(state, "Formatter: Auto-format on save %s", g_auto_format_enabled ? "ENABLED" : "DISABLED");
}

static void on_buffer_saved(EditorState *state, void *event_data) {
    (void)event_data;
    if (g_auto_format_enabled) {
        format_current_buffer(state);
    }
}

bool a2_plugin_init(const A2PluginAPI *api) {
    if (!api || api->api_version != A2_PLUGIN_API_VERSION) {
        return false;
    }
    g_api = api;

    g_api->register_command("format", cmd_format);
    g_api->register_command("fmt", cmd_format);
    g_api->register_command("format-toggle", cmd_format_toggle);
    g_api->register_command("autofmt-toggle", cmd_format_toggle);

    g_api->register_event_hook(A2_EVENT_BUFFER_SAVED, on_buffer_saved);

    return true;
}

void a2_plugin_cleanup(void) {
}
