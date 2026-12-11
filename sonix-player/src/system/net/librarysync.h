#ifndef SONIX_LIBRARYSYNC_H
#define SONIX_LIBRARYSYNC_H

#include <stdbool.h>

void library_sync_start(void);
bool library_sync_active(void);
void library_sync_cancel(void);

#endif
