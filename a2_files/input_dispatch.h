#ifndef INPUT_DISPATCH_H
#define INPUT_DISPATCH_H

#include "defs.h"

void process_editor_input(EditorState *state, wint_t ch, bool *should_exit);
bool handle_global_shortcut(int ch, bool alt, bool ctrl, bool *should_exit);

#endif // INPUT_DISPATCH_H
