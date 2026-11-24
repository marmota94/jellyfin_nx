// SPDX-License-Identifier: GPL-3.0-or-later

#include <aurore.hpp>
#include <curl/curl.h>

#include <chrono>
#include <cstdlib>
#include <future>
#include <string>
#include <system_error>
#include <utility>

#include "jellyfin.h"

int main()
{
    if (!aurore::Application::init())
        return EXIT_FAILURE;

    const bool httpReady = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    aurore::Application::createWindow("Jellyfin NX");
    aurore::Application::setGlobalQuit(true);

    auto* content = new aurore::Box(aurore::Axis::COLUMN);
    content->setPadding(48);
    content->setGap(24);
    content->setAlignItems(aurore::AlignItems::FLEX_START);

    auto* heading = new aurore::Label();
    heading->setText("Connect to Jellyfin");
    heading->setFontSize(36);
    content->addView(heading);

    auto* status = new aurore::Label();
    status->setWidthPercentage(100);
    status->setText(httpReady ? "Enter the HTTP address of your Jellyfin server."
                              : "Could not initialize the HTTP client.");
    content->addView(status);

    auto* connect = new aurore::Button();
    connect->setText("Enter server URL");
    connect->setStyle(&aurore::BUTTONSTYLE_PRIMARY);
    content->addView(connect);

    std::string url = "http://";
    std::future<std::string> probe;
    connect->registerClickAction([&](aurore::View*) {
        if (!httpReady || probe.valid())
            return true;

        auto* keyboard = aurore::Application::getPlatform()->getImeManager();
        keyboard->openForText([&](std::string input) {
            url = std::move(input);
            try {
                probe = std::async(std::launch::async, [address = url] {
                    char message[160];
                    jellyfin_check_server(address.c_str(), message, sizeof(message));
                    return std::string(message);
                });
                status->setText("Checking server…");
                connect->setState(aurore::ButtonState::DISABLED);
            } catch (const std::system_error&) {
                status->setText("Could not start the server check.");
            }
        }, "Jellyfin server URL", "Include the port or base path if configured.", 255, url);
        return true;
    });
    if (!httpReady)
        connect->setState(aurore::ButtonState::DISABLED);

    auto* frame = new aurore::AppletFrame(content);
    frame->setTitle("Jellyfin NX");
    aurore::Application::pushActivity(new aurore::Activity(frame));

    while (aurore::Application::mainLoop()) {
        if (probe.valid() && probe.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            status->setText(probe.get());
            connect->setState(aurore::ButtonState::ENABLED);
        }
    }

    if (probe.valid())
        probe.wait();
    if (httpReady)
        curl_global_cleanup();
    return EXIT_SUCCESS;
}
