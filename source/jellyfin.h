// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef JELLYFIN_H
#define JELLYFIN_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void jellyfin_check_server(const char *base_url, char *status, size_t status_size);

#ifdef __cplusplus
}
#endif

#endif
