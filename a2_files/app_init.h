#ifndef APP_INIT_H
#define APP_INIT_H

#include "defs.h"

typedef struct {
    const char *program_path;
    const char *target_filename;
    int target_line;
} AppInitOptions;

EditorState *app_initialize(const AppInitOptions *options);

#endif /* APP_INIT_H */
