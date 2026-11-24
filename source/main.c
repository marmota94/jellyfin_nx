#include <curl/curl.h>
#include <stdio.h>
#include <switch.h>

#include "jellyfin.h"

int main(void)
{
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);

    PadState pad;
    padInitializeDefault(&pad);

    bool sockets_ready = R_SUCCEEDED(socketInitializeDefault());
    bool http_ready = sockets_ready && curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    char url[256] = "http://";
    char status[160] = "";

    puts("Jellyfin NX\n");
    puts(http_ready ? "A  Enter server URL     +  Exit" : "Network initialization failed. Press + to exit.");
    consoleUpdate(NULL);

    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 pressed = padGetButtonsDown(&pad);
        if (pressed & HidNpadButton_Plus)
            break;

        if (http_ready && (pressed & HidNpadButton_A)) {
            SwkbdConfig keyboard;
            Result result = swkbdCreate(&keyboard, 0);
            if (R_SUCCEEDED(result)) {
                char input[sizeof(url)] = "";
                swkbdConfigMakePresetDefault(&keyboard);
                swkbdConfigSetInitialText(&keyboard, url);
                swkbdConfigSetStringLenMax(&keyboard, sizeof(input) - 1);
                result = swkbdShow(&keyboard, input, sizeof(input));
                swkbdClose(&keyboard);

                if (R_SUCCEEDED(result)) {
                    snprintf(url, sizeof(url), "%s", input);
                    consoleClear();
                    puts("Jellyfin NX\n\nChecking server...");
                    consoleUpdate(NULL);
                    jellyfin_check_server(url, status, sizeof(status));
                }
            } else {
                snprintf(status, sizeof(status), "Could not open the software keyboard.");
            }

            consoleClear();
            puts("Jellyfin NX\n\nA  Enter server URL     +  Exit\n");
            puts(status);
        }

        consoleUpdate(NULL);
    }

    if (http_ready)
        curl_global_cleanup();
    if (sockets_ready)
        socketExit();
    consoleExit(NULL);
    return 0;
}
