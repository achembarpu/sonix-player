#ifndef RESTART_H
#define RESTART_H

#include <stdbool.h>

// Keep the last handoff stage readable after the microSD log closes.
void restart_trace(const char *action, const char *stage);

// Ask BusyBox init to shut down normally. True means the request was sent.
bool restart_request(const char *action);

#endif
