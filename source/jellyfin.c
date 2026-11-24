// SPDX-License-Identifier: GPL-3.0-or-later

#include "jellyfin.h"

#include <curl/curl.h>
#include <stdio.h>
#include <string.h>

static size_t discard_response(char *data, size_t size, size_t count, void *context)
{
    (void)data;
    (void)context;
    return size * count;
}

void jellyfin_check_server(const char *base_url, char *status, size_t status_size)
{
    size_t scheme_length = 0;
    if (strncmp(base_url, "https://", sizeof("https://") - 1) == 0)
        scheme_length = sizeof("https://") - 1;
    else if (strncmp(base_url, "http://", sizeof("http://") - 1) == 0)
        scheme_length = sizeof("http://") - 1;

    if (scheme_length == 0 ||
        base_url[scheme_length] == '\0' || base_url[scheme_length] == '/' ||
        strpbrk(base_url, "@?#\\ \t\r\n")) {
        snprintf(status, status_size, "Enter an HTTP or HTTPS URL with no credentials or query.");
        return;
    }

    size_t length = strlen(base_url);
    while (length > scheme_length && base_url[length - 1] == '/')
        length--;

    char url[512];
    int written = snprintf(url, sizeof(url), "%.*s/System/Info/Public", (int)length, base_url);
    if (written < 0 || (size_t)written >= sizeof(url)) {
        snprintf(status, status_size, "The server URL is too long.");
        return;
    }

    CURL *curl = curl_easy_init();
    if (!curl) {
        snprintf(status, status_size, "Could not initialize the HTTP client.");
        return;
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_PROXY, "");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 3000L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 5000L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discard_response);
    curl_easy_setopt(curl, CURLOPT_SSLVERSION, (long)CURL_SSLVERSION_TLSv1_2);
#ifdef __SWITCH__
    // The console's trust store can lack Let's Encrypt's current roots.
    curl_easy_setopt(curl, CURLOPT_CAINFO, "romfs:/letsencrypt-roots.pem");
#endif

    CURLcode result = curl_easy_perform(curl);
    long http_status = 0;
    char *content_type = NULL;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
    curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &content_type);

    const char json_type[] = "application/json";
    if (result != CURLE_OK) {
        snprintf(status, status_size, "Connection failed: %s", curl_easy_strerror(result));
    } else if (http_status != 200) {
        snprintf(status, status_size, "Jellyfin endpoint returned HTTP %ld.", http_status);
    } else if (!content_type || strncmp(content_type, json_type, sizeof(json_type) - 1) != 0 ||
               (content_type[sizeof(json_type) - 1] != '\0' &&
                content_type[sizeof(json_type) - 1] != ';')) {
        snprintf(status, status_size, "The server response was not JSON.");
    } else {
        snprintf(status, status_size, "Jellyfin endpoint responded successfully.");
    }

    curl_easy_cleanup(curl);
}
