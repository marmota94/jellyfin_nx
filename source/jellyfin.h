#ifndef JELLYFIN_H
#define JELLYFIN_H

#include <stddef.h>

void jellyfin_check_server(const char *base_url, char *status, size_t status_size);

#endif
