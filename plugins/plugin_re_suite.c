#include "a2_plugin_api.h"
#include "a2_tmp.h"
#include "process_exec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
static const A2PluginAPI *g_api = NULL;

#define PLUGIN_NAME "Reverse Engineering Suite"

static bool g_use_radare2 = false;
static void run_re_tools_and_display(EditorState *state, const char *title,
                                     char *const *commands[], size_t command_count,
                                     bool fallback) {
    char tmp_path[512];
    int tmp_fd = a2_mkstemp("a2_re", tmp_path, sizeof(tmp_path));
    if (tmp_fd < 0) {
        g_api->set_status_msg(state, "RE Suite: could not create a temporary file");
        return;
    }
    FILE *f = fdopen(tmp_fd, "w");
    if (!f) close(tmp_fd);
    if (f) {
        fprintf(f, "======================================================================\n");
        fprintf(f, " %s\n", title);
        fprintf(f, "======================================================================\n\n");
        fclose(f);
    }
    int result = -1;
    for (size_t i = 0; i < command_count; i++) {
        FILE *out = fopen(tmp_path, "a");
        if (out) {
            fprintf(out, "Command:");
            for (size_t arg = 0; commands[i][arg]; arg++) {
                fprintf(out, " %s", commands[i][arg]);
            }
            fprintf(out, "\n\n");
            fclose(out);
        }
        result = run_argv_to_file(commands[i], tmp_path, true);
        if (fallback && result == 0) break;
    }
    g_api->create_new_window(tmp_path);
    g_api->set_status_msg(state, "RE Suite: Result opened in new split (%s)", title);
}

static void run_re_tool_and_display(EditorState *state, const char *title,
                                    char *const argv[]) {
    char *const *commands[] = {argv};
    run_re_tools_and_display(state, title, commands, 1, false);
}

static bool is_safe_symbol_name(const char *name) {
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '_' || *p == '.' ||
              *p == '$' || *p == ':' || *p == '@' || *p == '+' || *p == '-')) {
            return false;
        }
    }
    return true;
}

static void cmd_disasm(EditorState *state, const char *args) {
    char target[256] = {0};
    char func[256] = {0};
    if (args && strlen(args) > 0) {
        sscanf(args, "%255s %255s", target, func);
    }
    if (target[0] == '\0' && state && state->buffer.filename[0]) {
        snprintf(target, sizeof(target), "%s", state->buffer.filename);
    }
    if (target[0] == '\0') {
        g_api->set_status_msg(state, "RE Suite: Usage :disasm <file> [func]");
        return;
    }
    char bin_target[512];
    bool is_source = false;
    char *ext = strrchr(target, '.');
    if (ext && (strcmp(ext, ".c") == 0 || strcmp(ext, ".cpp") == 0)) {
        is_source = true;
        // Reserve a unique private file for the object code (gcc overwrites it).
        int obj_fd = a2_mkstemp("a2_disasm", bin_target, sizeof(bin_target));
        if (obj_fd < 0) {
            g_api->set_status_msg(state, "RE Suite: could not create a temporary file");
            return;
        }
        close(obj_fd);
        if (run_cmd("gcc", "-g", "-c", target, "-o", bin_target, NULL) != 0) {
            unlink(bin_target);
            g_api->set_status_msg(state, "RE Suite: Compilation failed for %s", target);
            return;
        }
    } else {
        strncpy(bin_target, target, sizeof(bin_target) - 1);
    }
    const char *engine_name = g_use_radare2 ? "Radare2/Cutter" : "Objdump";
    if (g_use_radare2) {
        if (func[0] != '\0') {
            if (!is_safe_symbol_name(func)) {
                g_api->set_status_msg(state, "RE Suite: Invalid function name.");
                return;
            }
            char cmd_str[512];
            snprintf(cmd_str, sizeof(cmd_str), "-AAA; pdf @ %s", func);
            char *const r2_cmd[] = {"r2", "-c", cmd_str, bin_target, NULL};
            if (g_api->create_terminal_window) {
                g_api->create_terminal_window(r2_cmd);
            }
        } else {
            char *const r2_cmd[] = {"r2", bin_target, NULL};
            if (g_api->create_terminal_window) {
                g_api->create_terminal_window(r2_cmd);
            }
        }
        g_api->set_status_msg(state, "Opening Radare2 for %s...", target);
        return;
    } else {
        // Formato objdump
        char *disasm_cmd[7] = {"objdump", "-d", "-M", "intel", NULL, NULL, NULL};
        char *const disasm_source_cmd[] = {
            "objdump", "-d", "-S", "-M", "intel", "--no-show-raw-insn", bin_target, NULL
        };
        char *const disasm_binary_cmd[] = {
            "objdump", "-d", "-M", "intel", "--no-show-raw-insn", bin_target, NULL
        };
        char *const *disasm_argv = disasm_cmd;
        if (func[0] != '\0') {
            disasm_cmd[4] = "--disassemble";
            disasm_cmd[5] = func;
            disasm_cmd[6] = bin_target;
        } else if (is_source) {
            disasm_argv = disasm_source_cmd;
        } else {
            disasm_argv = disasm_binary_cmd;
        }
        char title[1024];
        if (func[0] != '\0') {
            snprintf(title, sizeof(title), "Disassembly [%s] of '%s' in %s", engine_name, func, target);
        } else {
            snprintf(title, sizeof(title), "Disassembly [%s] of %s", engine_name, target);
        }
        g_api->set_status_msg(state, "Disassembling %s (%s)...", target, engine_name);
        run_re_tool_and_display(state, title, (char *const *)disasm_argv);
        if (is_source) unlink(bin_target);
    }
}

static void cmd_set_backend(EditorState *state, const char *args) {
    if (!args || strlen(args) == 0) {
        g_api->set_status_msg(state, "RE Engine atual: %s. Use :re-backend [objdump|r2]", 
            g_use_radare2 ? "Radare2" : "Objdump");
        return;
    }
    if (strcasecmp(args, "r2") == 0 || strcasecmp(args, "radare2") == 0 || strcasecmp(args, "cutter") == 0) {
        g_use_radare2 = true;
        if (g_api->save_plugin_settings) {
            g_api->save_plugin_settings();
        }
        g_api->set_status_msg(state, "RE Suite: Backend alterado para Radare2 / Cutter");
    } else if (strcasecmp(args, "objdump") == 0) {
        g_use_radare2 = false;
        if (g_api->save_plugin_settings) {
            g_api->save_plugin_settings();
        }
        g_api->set_status_msg(state, "RE Suite: Backend alterado para Objdump");
    } else {
        g_api->set_status_msg(state, "RE Suite: Opção inválida. Use 'objdump' ou 'r2'");
    }
}
static void cmd_elf(EditorState *state, const char *args) {
    char target[512] = {0};
    if (args && strlen(args) > 0) strncpy(target, args, sizeof(target) - 1);
    else if (state && state->buffer.filename[0]) snprintf(target, sizeof(target), "%s", state->buffer.filename);
    if (target[0] == '\0') {
        g_api->set_status_msg(state, "RE Suite: Usage :elf <file>");
        return;
    }
    char *const readelf_cmd[] = {"readelf", "-h", "-l", target, NULL};
    
    char title[1024];
    snprintf(title, sizeof(title), "ELF Header & Program Headers of %s", target);
    run_re_tool_and_display(state, title, readelf_cmd);
}
static void cmd_sections(EditorState *state, const char *args) {
    char target[512] = {0};
    if (args && strlen(args) > 0) strncpy(target, args, sizeof(target) - 1);
    else if (state && state->buffer.filename[0]) snprintf(target, sizeof(target), "%s", state->buffer.filename);
    if (target[0] == '\0') {
        g_api->set_status_msg(state, "RE Suite: Usage :sections <file>");
        return;
    }
    char *const cmd[] = {"readelf", "-S", target, NULL};
    char title[1024];
    snprintf(title, sizeof(title), "ELF Section Headers of %s", target);
    run_re_tool_and_display(state, title, cmd);
}
static void cmd_symbols(EditorState *state, const char *args) {
    char target[512] = {0};
    if (args && strlen(args) > 0) strncpy(target, args, sizeof(target) - 1);
    else if (state && state->buffer.filename[0]) snprintf(target, sizeof(target), "%s", state->buffer.filename);
    if (target[0] == '\0') {
        g_api->set_status_msg(state, "RE Suite: Usage :symbols <file>");
        return;
    }
    char *const nm_cmd[] = {"nm", "-C", "--demangle", target, NULL};
    char *const readelf_cmd[] = {"readelf", "-s", "--demangle", target, NULL};
    char *const *commands[] = {nm_cmd, readelf_cmd};
    char title[1024];
    snprintf(title, sizeof(title), "Symbol Table of %s", target);
    run_re_tools_and_display(state, title, commands, 2, true);
}
static void cmd_imports(EditorState *state, const char *args) {
    char target[512] = {0};
    if (args && strlen(args) > 0) strncpy(target, args, sizeof(target) - 1);
    else if (state && state->buffer.filename[0]) snprintf(target, sizeof(target), "%s", state->buffer.filename);
    if (target[0] == '\0') {
        g_api->set_status_msg(state, "RE Suite: Usage :imports <file>");
        return;
    }
    char *const ldd_cmd[] = {"ldd", target, NULL};
    char *const readelf_cmd[] = {"readelf", "-d", target, NULL};
    char *const *commands[] = {ldd_cmd, readelf_cmd};
    char title[1024];
    snprintf(title, sizeof(title), "Shared Libraries & Dependencies of %s", target);
    run_re_tools_and_display(state, title, commands, 2, false);
}
static void cmd_relocs(EditorState *state, const char *args) {
    char target[512] = {0};
    if (args && strlen(args) > 0) strncpy(target, args, sizeof(target) - 1);
    else if (state && state->buffer.filename[0]) snprintf(target, sizeof(target), "%s", state->buffer.filename);
    if (target[0] == '\0') {
        g_api->set_status_msg(state, "RE Suite: Usage :relocs <file>");
        return;
    }
    char *const cmd[] = {"readelf", "-r", target, NULL};
    char title[1024];
    snprintf(title, sizeof(title), "Relocations (GOT/PLT) of %s", target);
    run_re_tool_and_display(state, title, cmd);
}
static void cmd_checksec(EditorState *state, const char *args) {
    char target[512] = {0};
    if (args && strlen(args) > 0) strncpy(target, args, sizeof(target) - 1);
    else if (state && state->buffer.filename[0]) snprintf(target, sizeof(target), "%s", state->buffer.filename);
    if (target[0] == '\0') {
        g_api->set_status_msg(state, "RE Suite: Usage :checksec <file>");
        return;
    }
    char title[1024];
    snprintf(title, sizeof(title), "Security Mitigations Check (checksec) of %s", target);
    char program_headers[65536] = {0};
    char symbols[65536] = {0};
    char header[65536] = {0};
    char *const phdr_argv[] = {"readelf", "-l", target, NULL};
    char *const symbols_argv[] = {"readelf", "-s", target, NULL};
    char *const header_argv[] = {"readelf", "-h", target, NULL};
    run_argv_capture(phdr_argv, program_headers, sizeof(program_headers));
    run_argv_capture(symbols_argv, symbols, sizeof(symbols));
    run_argv_capture(header_argv, header, sizeof(header));

    bool executable_stack = false;
    const char *stack = strstr(program_headers, "GNU_STACK");
    if (stack) {
        const char *line_end = strchr(stack, '\n');
        if (strstr(stack, "RWE") && (!line_end || strstr(stack, "RWE") < line_end)) {
            executable_stack = true;
        } else if (line_end) {
            const char *next_line = line_end + 1;
            const char *next_end = strchr(next_line, '\n');
            const char *flags = strstr(next_line, "RWE");
            if (flags && (!next_end || flags < next_end)) executable_stack = true;
        }
    }

    char tmp_path[512];
    int tmp_fd = a2_mkstemp("a2_re", tmp_path, sizeof(tmp_path));
    if (tmp_fd < 0) {
        g_api->set_status_msg(state, "RE Suite: could not create a temporary file");
        return;
    }
    FILE *f = fdopen(tmp_fd, "w");
    if (f) {
        fprintf(f, "[+] Analyzing binary security mitigations for %s:\n", target);
        fprintf(f, "RELRO:    %s\n", strstr(program_headers, "GNU_RELRO") ? "Full/Partial RELRO" : "No RELRO");
        fprintf(f, "Stack:    %s\n", strstr(symbols, "__stack_chk_fail") ? "Canary found" : "No Canary");
        fprintf(f, "NX Bit:   %s\n", executable_stack ? "NX Disabled (Executable Stack!)" : "NX Enabled");
        fprintf(f, "PIE:      %s\n", strstr(header, "DYN (Position-Independent Executable file)") ? "PIE Enabled" : "No PIE");
        fclose(f);
    } else {
        close(tmp_fd);
        g_api->set_status_msg(state, "RE Suite: could not write temporary output");
        return;
    }
    g_api->create_new_window(tmp_path);
    g_api->set_status_msg(state, "RE Suite: Result opened in new split (%s)", title);
}
static void cmd_strings(EditorState *state, const char *args) {
    char target[256] = {0};
    int min_len = 4;
    if (args && strlen(args) > 0) {
        sscanf(args, "%255s %d", target, &min_len);
    }
    if (target[0] == '\0' && state && state->buffer.filename[0]) {
        snprintf(target, sizeof(target), "%s", state->buffer.filename);
    }
    if (target[0] == '\0') {
        g_api->set_status_msg(state, "RE Suite: Usage :strings <file> [min_len]");
        return;
    }
    if (min_len <= 0) min_len = 4;
    char min_len_arg[16];
    snprintf(min_len_arg, sizeof(min_len_arg), "%d", min_len);
    char *const cmd[] = {"strings", "-a", "-n", min_len_arg, target, NULL};
    char title[1024];
    snprintf(title, sizeof(title), "Printable Strings (len >= %d) of %s", min_len, target);
    run_re_tool_and_display(state, title, cmd);
}

static bool g_dec_use_ghidra = true;

static void cmd_decompile(EditorState *state, const char *args) {
    char target[256] = {0};
    char func[256] = {0};
    if (args && strlen(args) > 0) {
        sscanf(args, "%255s %255s", target, func);
    }
    if (target[0] == '\0' && state && state->buffer.filename[0]) {
        snprintf(target, sizeof(target), "%s", state->buffer.filename);
    }
    if (target[0] == '\0') {
        g_api->set_status_msg(state, "RE Suite: Usage :decompile <file> [func]");
        return;
    }
    if (func[0] != '\0' && !is_safe_symbol_name(func)) {
        g_api->set_status_msg(state, "RE Suite: Invalid function name.");
        return;
    }
    char bin_target[512];
    strncpy(bin_target, target, sizeof(bin_target) - 1);
    
    char cmd_str[512];
    const char *dec_cmd = g_dec_use_ghidra ? "pdg" : "pdc";
    if (func[0] != '\0') {
        snprintf(cmd_str, sizeof(cmd_str), "-AAA; s %s; %s", func, dec_cmd);
    } else {
        snprintf(cmd_str, sizeof(cmd_str), "-AAA; s main; %s", dec_cmd);
    }
    
    char *const decomp_cmd[] = {"r2", "-c", cmd_str, bin_target, NULL};
    
    if (g_api->create_terminal_window) {
        g_api->create_terminal_window(decomp_cmd);
    }

    g_api->set_status_msg(state, "RE Suite: Decompilation [%s] opened in new split", g_dec_use_ghidra ? "Ghidra" : "Radare2");
    // g_api->set_status_msg(state, decomp_cmd[3]);


}

static void cmd_dec_backend(EditorState *state, const char *args) {
    if (!args || strlen(args) == 0) {
        g_api->set_status_msg(state, "Dec Engine atual: %s. Use :dec-backend [ghidra|r2]", 
            g_dec_use_ghidra ? "Ghidra" : "Radare2");
        return;
    }
    if (strcasecmp(args, "ghidra") == 0) {
        g_dec_use_ghidra = true;
        if (g_api->save_plugin_settings) g_api->save_plugin_settings();
        g_api->set_status_msg(state, "RE Suite: Decompiler alterado para Ghidra (pdg)");
    } else if (strcasecmp(args, "r2") == 0 || strcasecmp(args, "radare2") == 0 || strcasecmp(args, "pdc") == 0) {
        g_dec_use_ghidra = false;
        if (g_api->save_plugin_settings) g_api->save_plugin_settings();
        g_api->set_status_msg(state, "RE Suite: Decompiler alterado para Radare2 (pdc)");
    } else {
        g_api->set_status_msg(state, "RE Suite: Opção inválida. Use 'ghidra' ou 'r2'");
    }
}

static void cmd_repl(EditorState *state, const char *args) {
    (void)args;
    char *const cmd[] = {"python3", NULL};
    if (g_api->create_terminal_window) {
        g_api->create_terminal_window(cmd);
    }
    g_api->set_status_msg(state, "RE Suite: Opened Python REPL");
}
static void cmd_hex(EditorState *state, const char *args) {
    char target[512] = {0};
    if (args && strlen(args) > 0) strncpy(target, args, sizeof(target) - 1);
    else if (state && state->buffer.filename[0]) snprintf(target, sizeof(target), "%s", state->buffer.filename);
    if (target[0] == '\0') {
        g_api->set_status_msg(state, "RE Suite: Usage :hex <file>");
        return;
    }
    char *const cmd[] = {"hexdump", "-C", target, NULL};
    char title[1024];
    snprintf(title, sizeof(title), "Hexadecimal Dump of %s", target);
    run_re_tool_and_display(state, title, cmd);
}
A2_PLUGIN_DEFINE_INFO(
    PLUGIN_NAME,
    "lucasplaygaemes",
    "1.1.0",
    "Reverse Engineering commands: :disasm, :dec, :repl, :elf, :symbols, :checksec... (run :re-suite for full manual)"
);

static void cmd_re_suite_info(EditorState *state, const char *args) {
    (void)args;
    char tmp_path[512];
    int tmp_fd = a2_mkstemp("a2_re_suite_man", tmp_path, sizeof(tmp_path));
    FILE *f = (tmp_fd >= 0) ? fdopen(tmp_fd, "w") : NULL;
    if (tmp_fd >= 0 && !f) close(tmp_fd);
    if (f) {
        fprintf(f, "=========================================================\n");
        fprintf(f, "               REVERSE ENGINEERING SUITE                 \n");
        fprintf(f, "=========================================================\n\n");
        fprintf(f, "This plugin provides reverse engineering capabilities directly\n");
        fprintf(f, "within the a2 editor.\n\n");
        fprintf(f, "--- MAIN COMMANDS ---\n");
        fprintf(f, ":disasm <file> [func]  - Disassemble binary/function\n");
        fprintf(f, ":dec <file> [func]     - Decompile binary/function to C\n");
        fprintf(f, ":repl                  - Open an interactive Python3 REPL\n");
        fprintf(f, "\n--- ANALYSIS COMMANDS ---\n");
        fprintf(f, ":elf <file>            - View ELF Header\n");
        fprintf(f, ":sections <file>       - View ELF Sections\n");
        fprintf(f, ":symbols <file>        - View Symbol Table\n");
        fprintf(f, ":imports <file>        - View Dependencies/Imports\n");
        fprintf(f, ":relocs <file>         - View Relocations (GOT/PLT)\n");
        fprintf(f, ":checksec <file>       - View Security Mitigations\n");
        fprintf(f, ":strings <file> [len]  - Extract printable strings\n");
        fprintf(f, ":hex <file>            - Hexadecimal Dump\n");
        fprintf(f, "\n--- SETTINGS ---\n");
        fprintf(f, ":re-backend [r2|objdump]   - Set disassembler engine\n");
        fprintf(f, ":dec-backend [ghidra|r2]   - Set decompiler engine\n");
        fprintf(f, "\n* Settings can also be toggled via the Plugins menu.\n");
        fclose(f);
    }
    if (g_api->display_output_screen) {
        g_api->display_output_screen("RE Suite Manual", tmp_path);
    } else {
        g_api->set_status_msg(state, "RE Suite Active! Commands: :disasm, :dec, :repl, :checksec, :symbols...");
    }
}
bool a2_plugin_init(const A2PluginAPI *api) {
    if (!api || api->api_version != A2_PLUGIN_API_VERSION) {
        return false;
    }
    g_api = api;
    // Registra comandos do editor
    g_api->register_command("disasm", cmd_disasm);
    g_api->register_command("re-backend", cmd_set_backend);
    g_api->register_command("elf", cmd_elf);
    g_api->register_command("sections", cmd_sections);
    g_api->register_command("symbols", cmd_symbols);
    g_api->register_command("nm", cmd_symbols);
    g_api->register_command("imports", cmd_imports);
    g_api->register_command("deps", cmd_imports);
    g_api->register_command("relocs", cmd_relocs);
    g_api->register_command("checksec", cmd_checksec);
    g_api->register_command("strings", cmd_strings);
    g_api->register_command("hex", cmd_hex);
    g_api->register_command("re-suite", cmd_re_suite_info);
    
    g_api->register_command("decompile", cmd_decompile);
    g_api->register_command("dec", cmd_decompile);
    g_api->register_command("dec-backend", cmd_dec_backend);
    g_api->register_command("repl", cmd_repl);

    // Registra no submenu do menu de plugins do a2
    g_api->register_plugin_setting_bool(
        PLUGIN_NAME,
        "Use Radare2 Engine",
        &g_use_radare2,
        "Use Radare2/Cutter instead of Objdump for disassembly"
    );
    g_api->register_plugin_setting_bool(
        PLUGIN_NAME,
        "Use Ghidra Decompiler",
        &g_dec_use_ghidra,
        "Use Ghidra (pdg) instead of Radare2 (pdc) for decompilation"
    );
    return true;
}
void a2_plugin_cleanup(void) {
}
