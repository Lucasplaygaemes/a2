#ifndef LIFECYCLE_H
#define LIFECYCLE_H

#include <stdbool.h>

void lifecycle_install_signal_handlers(void);
int lifecycle_shutdown(int exit_code, bool headless_mode);

#endif /* LIFECYCLE_H */
