// SPDX-License-Identifier: GPL-3.0-or-later

#include <aurore.hpp>
#include <aurore/cadran.hpp>
#include <curl/curl.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <future>
#include <random>
#include <string>
#include <utility>

#include "jellyfin.hpp"

namespace {
using namespace aurore;

std::string makeDeviceId()
{
    std::array<unsigned char, 16> bytes{};
#ifdef __SWITCH__
    randomGet(bytes.data(), bytes.size());
#else
    std::random_device random;
    for (auto& byte : bytes)
        byte = static_cast<unsigned char>(random());
#endif
    std::string id;
    constexpr char hex[] = "0123456789abcdef";
    for (auto byte : bytes) {
        id += hex[byte >> 4];
        id += hex[byte & 15];
    }
    return id;
}

Label* label(Box* box, const std::string& text, float size = 20)
{
    auto* view = new Label();
    view->setFontSize(size);
    view->setText(text);
    box->addView(view);
    return view;
}

std::string itemKind(const jellyfin::Item& item)
{
    if (item.collection == "movies") return "Movies";
    if (item.collection == "tvshows") return "TV series";
    if (item.collection == "music") return "Music";
    if (item.collection == "boxsets" || item.type == "BoxSet") return "Collection";
    if (item.collection == "homevideos") return "Photos and videos";
    if (item.type == "MusicAlbum") return "Album";
    if (item.type == "MusicArtist") return "Artist";
    if (item.type == "CollectionFolder" || item.type.empty()) return "Library";
    return item.type;
}

enum class Screen { Login, Home, Browse, Details, Settings };
enum class Operation { Check, SignIn, Libraries, Browse, SignOut };

struct Reply {
    jellyfin::Session session;
    jellyfin::Page page;
    std::string error;
    long status = 0;
};

struct Folder {
    std::string id;
    std::string title;
    int start = 0;
};

class App {
public:
    explicit App(bool networkReady) : networkReady(networkReady)
    {
        auto* content = new Box(Axis::COLUMN);
        body = new Box(Axis::COLUMN);
        body->setGrow(1);
        body->setPadding(28, 48, 22, 48);
        body->setGap(16);
        content->addView(body);

        frame = new AppletFrame(content);
        frame->setTitle("Jellyfin NX");
        frame->registerAction("Back", BUTTON_B, [this](View*) {
            back();
            return true;
        });
        if (!networkReady)
            message = "Could not initialize the network client.";
        render();
        Application::pushActivity(new Activity(frame));
    }

    void tick()
    {
        if (job.valid() && job.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            complete(job.get());
        if (dirty)
            render();
    }

    void wait()
    {
        if (job.valid())
            job.wait();
    }

private:
    Box* body;
    AppletFrame* frame;
    View* preferred = nullptr;
    const bool networkReady;
    const std::string deviceId = makeDeviceId();
    Screen screen = Screen::Login;
    Operation operation = Operation::Check;
    std::future<Reply> job;
    bool dirty = true;
    bool loadFailed = false;
    int pageSize = 30;
    std::string server = "https://";
    std::string username;
    std::string message;
    jellyfin::Session session;
    jellyfin::Page libraryPage;
    jellyfin::Page itemPage;
    jellyfin::Item selected;
    std::vector<Folder> folders;
    std::string restoreItem;

    template <class Work>
    void run(Operation kind, const char* pending, Work work)
    {
        if (!networkReady || job.valid())
            return;
        try {
            job = std::async(std::launch::async, [work = std::move(work)] {
                Reply reply;
                try {
                    work(reply);
                } catch (const jellyfin::Error& error) {
                    reply.error = error.what();
                    reply.status = error.status;
                } catch (const std::exception&) {
                    reply.error = "Could not process the Jellyfin response.";
                }
                return reply;
            });
            operation = kind;
            message = pending;
            loadFailed = false;
        } catch (const std::exception&) {
            message = "Could not start the Jellyfin request.";
            loadFailed = kind == Operation::Browse || kind == Operation::Libraries;
        }
        dirty = true;
    }

    void complete(Reply reply)
    {
        dirty = true;
        message.clear();
        if (operation == Operation::SignOut) {
            clearSession(reply.error.empty() || reply.status == 401 ? "Signed out."
                : "Signed out on this Switch. Jellyfin could not confirm session revocation.");
            return;
        }
        if (!reply.error.empty()) {
            if (reply.status == 401 && (operation == Operation::Libraries || operation == Operation::Browse)) {
                clearSession("Your session expired. Sign in again.");
                return;
            }
            loadFailed = operation == Operation::Browse || operation == Operation::Libraries;
            message = operation == Operation::SignIn && (reply.status == 401 || reply.status == 403)
                ? "Sign-in was denied. Check your username, password, and account access."
                : std::move(reply.error);
            return;
        }

        switch (operation) {
            case Operation::Check:
                message = "Jellyfin is reachable.";
                break;
            case Operation::SignIn:
                session = std::move(reply.session);
                screen = Screen::Home;
                loadLibraries();
                break;
            case Operation::Libraries:
                libraryPage = std::move(reply.page);
                break;
            case Operation::Browse:
                itemPage = std::move(reply.page);
                break;
            case Operation::SignOut:
                break;
        }
    }

    void clearSession(const std::string& notice)
    {
        session = {};
        username.clear();
        folders.clear();
        libraryPage = {};
        itemPage = {};
        selected = {};
        restoreItem.clear();
        loadFailed = false;
        screen = Screen::Login;
        message = notice;
        dirty = true;
    }

    void checkConnection()
    {
        run(Operation::Check, "Checking connection…", [address = server](Reply&) {
            jellyfin::checkServer(address);
        });
    }

    void signIn()
    {
        if (!server.starts_with("https://") || server.size() == 8 || username.empty()) {
            message = "Enter an HTTPS server URL and your username.";
            dirty = true;
            return;
        }

        auto* ime = Application::getPlatform()->getImeManager();
        ime->openForPassword([this](std::string password) {
            run(Operation::SignIn, "Signing in…",
                [address = server, device = deviceId, user = username, password = std::move(password)](Reply& reply) {
                    reply.session = jellyfin::signIn(address, device, user, password);
                });
        }, "Jellyfin password", "Leave blank if your account has no password.", 256);
    }

    void loadLibraries()
    {
        run(Operation::Libraries, "Loading libraries…", [connection = session](Reply& reply) {
            reply.page = jellyfin::libraries(connection);
        });
    }

    void loadItems()
    {
        itemPage = {};
        run(Operation::Browse, "Loading titles…",
            [connection = session, folder = folders.back(), limit = pageSize](Reply& reply) {
                reply.page = jellyfin::children(connection, folder.id, folder.start, limit);
            });
    }

    void openFolder(const jellyfin::Item& item)
    {
        restoreItem.clear();
        folders.push_back({item.id, item.name});
        screen = Screen::Browse;
        loadItems();
    }

    void back()
    {
        if (job.valid())
            return;
        message.clear();
        dirty = true;
        if (screen == Screen::Details) {
            restoreItem = selected.id;
            screen = Screen::Browse;
        } else if (screen == Screen::Settings) {
            screen = Screen::Home;
        } else if (screen == Screen::Browse) {
            folders.pop_back();
            if (folders.empty()) {
                screen = Screen::Home;
                loadFailed = false;
            } else {
                loadItems();
            }
        }
    }

    Button* button(Box* parent, const std::string& id, const std::string& title,
                   std::function<void()> action, bool primary = false, bool networkAction = false)
    {
        auto* view = new Button();
        view->setId(id);
        view->setText(title);
        view->setMinHeight(48);
        view->setStyle(primary ? &BUTTONSTYLE_PRIMARY : &BUTTONSTYLE_BORDERED);
        view->registerClickAction([this, action = std::move(action)](View*) {
            if (!job.valid())
                action();
            return true;
        });
        if (job.valid() || (networkAction && !networkReady))
            view->setState(ButtonState::DISABLED);
        parent->addView(view);
        return view;
    }

    DetailCell* cell(Box* parent, const std::string& id, const std::string& title,
                     const std::string& detail, std::function<void()> action)
    {
        auto* view = new DetailCell();
        view->setId(id);
        view->setText(title);
        view->setDetailText(detail);
        view->title->setSingleLine(true);
        view->detail->setSingleLine(true);
        view->detail->setMaxWidth(550);
        view->addGestureRecognizer(new TapGestureRecognizer(view));
        view->registerClickAction([this, action = std::move(action)](View*) {
            if (!job.valid())
                action();
            return true;
        });
        view->setActionsAvailable(!job.valid());
        parent->addView(view);
        return view;
    }

    Box* row(Box* parent)
    {
        auto* box = new Box(Axis::ROW);
        box->setGap(14);
        parent->addView(box);
        return box;
    }

    Box* scroll(ScrollingBehavior behavior = ScrollingBehavior::CENTERED)
    {
        auto* viewport = new ScrollingFrame();
        viewport->setGrow(1);
        viewport->setScrollingBehavior(behavior);
        auto* list = new Box(Axis::COLUMN);
        list->setGap(10);
        list->setPadding(8, 12, 12, 8);
        viewport->setContentView(list);
        body->addView(viewport);
        return list;
    }

    void loginScreen()
    {
        label(body, "Sign in to Jellyfin", 34);
        auto* card = new cadran::Card();
        card->setPadding(22);
        card->setGap(12);
        body->addView(card);
        preferred = cell(card, "server", "Server URL", server, [this] {
            Application::getPlatform()->getImeManager()->openForText([this](std::string value) {
                server = std::move(value);
                message.clear();
                dirty = true;
            }, "Jellyfin server URL", "Include the port or base path if configured.", 255, server);
        });
        View* user = cell(card, "username", "Username", username.empty() ? "Enter username" : username, [this] {
            Application::getPlatform()->getImeManager()->openForText([this](std::string value) {
                username = std::move(value);
                message.clear();
                dirty = true;
            }, "Jellyfin username", "", 128, username);
        });
        auto* actions = row(body);
        auto* submit = button(actions, "sign-in", "Sign in", [this] { signIn(); }, true, true);
        button(actions, "check", "Check connection", [this] { checkConnection(); }, false, true);
        if (server.size() > 8)
            preferred = username.empty() ? user : submit;
        label(body, message.empty() ? "Enter your server URL and username. Sign-in opens the password keyboard."
                                    : message);
    }

    void homeScreen()
    {
        label(body, "Your libraries", 34);
        auto* actions = row(body);
        button(actions, "settings", "Settings", [this] {
            message.clear();
            screen = Screen::Settings;
            dirty = true;
        });
        button(actions, "refresh", loadFailed ? "Retry" : "Refresh", [this] { loadLibraries(); });
        if (!message.empty())
            label(body, message);
        if (libraryPage.items.empty()) {
            if (!job.valid() && !loadFailed)
                label(body, "Your account has no visible libraries.");
            return;
        }

        auto* list = scroll();
        auto* card = new cadran::Card();
        list->addView(card);
        for (const auto& item : libraryPage.items) {
            auto kind = itemKind(item);
            auto* view = cell(card, "library-" + item.id, item.name,
                              (kind == item.name ? "" : kind + "  ") + std::string("›"),
                              [this, item] { openFolder(item); });
            if (!preferred)
                preferred = view;
        }
    }

    void browseScreen()
    {
        const auto& folder = folders.back();
        label(body, folder.title, 34)->setSingleLine(true);
        auto* actions = row(body);
        button(actions, "back", "Back", [this] { back(); });
        if (loadFailed)
            preferred = button(actions, "retry", "Retry", [this] { loadItems(); }, true);
        if (folder.start > 0)
            button(actions, "previous", "Previous page", [this] {
                folders.back().start = std::max(0, folders.back().start - pageSize);
                loadItems();
            });
        if (folder.start + pageSize < itemPage.total)
            button(actions, "next", "Next page", [this] {
                folders.back().start += pageSize;
                loadItems();
            });
        if (!message.empty())
            label(body, message);
        if (itemPage.items.empty()) {
            if (!job.valid() && !loadFailed)
                label(body, "There are no titles on this page.");
            return;
        }

        label(body, "Page " + std::to_string(folder.start / pageSize + 1) +
                    "  ·  " + std::to_string(itemPage.total) + " titles", 18);
        auto* list = scroll();
        auto* card = new cadran::Card();
        list->addView(card);
        for (const auto& item : itemPage.items) {
            const auto detail = item.year ? std::to_string(item.year) : itemKind(item);
            auto* view = cell(card, "item-" + item.id, item.name, detail + "  ›", [this, item] {
                if (item.folder)
                    openFolder(item);
                else {
                    selected = item;
                    screen = Screen::Details;
                    dirty = true;
                }
            });
            if (!preferred || item.id == restoreItem)
                preferred = view;
        }
        restoreItem.clear();
    }

    void detailsScreen()
    {
        label(body, selected.name, 34)->setSingleLine(true);
        const auto year = selected.year ? "  ·  " + std::to_string(selected.year) : "";
        label(body, itemKind(selected) + year);
        preferred = button(row(body), "back", "Back to titles", [this] { back(); });
        auto* overview = scroll(ScrollingBehavior::NATURAL);
        label(overview, selected.overview.empty() ? "No description is available." : selected.overview);
    }

    void settingsScreen()
    {
        label(body, "Settings", 34);
        auto* card = new cadran::Card();
        card->setPadding(22);
        card->setGap(12);
        body->addView(card);
        label(card, "Signed in as " + username, 24);
        label(card, session.server, 18);
        label(card, "Library display", 18);
        preferred = cell(card, "page-size", "Titles per page", std::to_string(pageSize), [this] {
            pageSize = pageSize == 30 ? 50 : pageSize == 50 ? 100 : 30;
            dirty = true;
        });
        auto* actions = row(body);
        button(actions, "back", "Back", [this] { back(); });
        button(actions, "check", "Check connection", [this] { checkConnection(); });
        button(actions, "sign-out", "Sign out", [this] {
            auto* dialog = new Dialog("Sign out of Jellyfin on this Switch?");
            dialog->addButton("Cancel", [] {});
            dialog->addButton("Sign out", [this] {
                run(Operation::SignOut, "Signing out…", [connection = session](Reply&) {
                    jellyfin::signOut(connection);
                });
            });
            dialog->open();
        });
        if (!message.empty())
            label(body, message);
    }

    void render()
    {
        dirty = false;
        preferred = nullptr;
        body->clearViews();
        switch (screen) {
            case Screen::Login: loginScreen(); break;
            case Screen::Home: homeScreen(); break;
            case Screen::Browse: browseScreen(); break;
            case Screen::Details: detailsScreen(); break;
            case Screen::Settings: settingsScreen(); break;
        }
        frame->setActionAvailable(BUTTON_B, !job.valid() && screen != Screen::Login && screen != Screen::Home);
        const auto stack = Application::getActivitiesStack();
        if (!stack.empty() && stack.back()->getContentView() == frame)
            Application::giveFocus(preferred ? preferred : body);
    }
};
} // namespace

int main()
{
    if (!Application::init())
        return EXIT_FAILURE;

    const bool networkReady = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    Application::createWindow("Jellyfin NX");
    Application::setGlobalQuit(true);

    App app(networkReady);
    while (Application::mainLoop())
        app.tick();

    app.wait();
    if (networkReady)
        curl_global_cleanup();
    return EXIT_SUCCESS;
}
