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
#include <optional>
#include <random>
#include <string>
#include <utility>

#include "jellyfin.hpp"
#include "poster_gallery.hpp"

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
    int unfilteredStart = 0;
    std::string query;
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
        frame->registerAction("Previous page", BUTTON_LB, [this](View*) {
            turnPage(-1);
            return true;
        }, true);
        frame->registerAction("Next page", BUTTON_RB, [this](View*) {
            turnPage(1);
            return true;
        }, true);
        if (!networkReady) {
            message = "Could not initialize the network client.";
            loginError = true;
        } else {
            try {
                if (auto login = jellyfin::loadLogin()) {
                    session = std::move(login->session);
                    server = session.server;
                    deviceId = session.deviceId;
                    username = std::move(login->username);
                    screen = Screen::Home;
                    loadLibraries();
                }
            } catch (const jellyfin::Error& error) {
                showLoginError(error.what(), "server");
            }
        }
        render();
        Application::pushActivity(new Activity(frame));
    }

    void tick()
    {
        if (job.valid() && job.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            complete(job.get());
        if (dirty)
            render();
        posters.tick(session);
    }

    void wait()
    {
        if (job.valid())
            job.wait();
        posters.wait();
    }

private:
    Box* body;
    AppletFrame* frame;
    View* preferred = nullptr;
    const bool networkReady;
    std::string deviceId = makeDeviceId();
    Screen screen = Screen::Login;
    Operation operation = Operation::Check;
    std::future<Reply> job;
    bool dirty = true;
    bool loadFailed = false;
    int pageSize = 30;
    std::string server;
    std::string username;
    std::optional<std::string> password;
    const char* loginFocus = nullptr;
    bool loginError = false;
    std::string message;
    std::string saveWarning;
    jellyfin::Session session;
    jellyfin::Page libraryPage;
    jellyfin::Page itemPage;
    jellyfin::Item selected;
    std::vector<Folder> folders;
    std::string restoreItem;
    PosterGallery posters;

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
            loginError = false;
            loadFailed = false;
        } catch (const std::exception&) {
            message = "Could not start the Jellyfin request.";
            loginError = screen == Screen::Login;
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
                try {
                    jellyfin::forgetLogin();
                    clearSession("Your session expired. Sign in again.");
                } catch (const jellyfin::Error&) {
                    clearSession("Your session expired. The SD card still has the old login.");
                }
                return;
            }
            loadFailed = operation == Operation::Browse || operation == Operation::Libraries;
            const bool denied = operation == Operation::SignIn && (reply.status == 401 || reply.status == 403);
            message = denied
                ? "Sign-in was denied. Check your username, password, and account access."
                : std::move(reply.error);
            if (screen == Screen::Login) {
                loginError = true;
                loginFocus = denied ? "password" : "server";
            }
            return;
        }

        switch (operation) {
            case Operation::Check:
                message = "Jellyfin is reachable.";
                break;
            case Operation::SignIn:
                session = std::move(reply.session);
                try {
                    jellyfin::saveLogin(session, username);
                } catch (const jellyfin::Error&) {
                    saveWarning = "Signed in for this session. The SD card could not save the login.";
                }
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
        password.reset();
        saveWarning.clear();
        loginFocus = nullptr;
        loginError = false;
        folders.clear();
        libraryPage = {};
        itemPage = {};
        selected = {};
        restoreItem.clear();
        posters.forgetSession();
        loadFailed = false;
        screen = Screen::Login;
        message = notice;
        dirty = true;
    }

    void checkConnection()
    {
        if (server.empty()) {
            showLoginError("Enter a server address before checking the connection.", "server");
            return;
        }
        run(Operation::Check, "Checking connection…", [address = server](Reply&) {
            jellyfin::checkServer(address);
        });
    }

    void showLoginError(const std::string& text, const char* field)
    {
        message = text;
        loginFocus = field;
        loginError = dirty = true;
    }

    void editPassword(bool submit)
    {
        auto* ime = Application::getPlatform()->getImeManager();
        ime->openForPassword([this, submit](std::string value) {
            password = std::move(value);
            message.clear();
            loginError = false;
            dirty = true;
            if (submit)
                signIn();
        }, "Jellyfin password", "Leave blank if your account has no password.", 256);
    }

    void signIn()
    {
        if (server.empty()) {
            showLoginError("Enter your Jellyfin server address.", "server");
        } else if (!server.starts_with("https://")) {
            showLoginError("Sign-in requires an HTTPS server URL.", "server");
        } else if (username.empty()) {
            showLoginError("Enter your Jellyfin username.", "username");
        } else if (!password) {
            editPassword(true);
        } else {
            auto credential = std::exchange(password, std::nullopt);
            run(Operation::SignIn, "Signing in…",
                [address = server, device = deviceId, user = username, secret = std::move(*credential)](Reply& reply) {
                    reply.session = jellyfin::signIn(address, device, user, secret);
                });
        }
    }

    void loadLibraries()
    {
        run(Operation::Libraries, "Loading libraries…", [connection = session](Reply& reply) {
            reply.page = jellyfin::libraries(connection);
        });
    }

    void signOut()
    {
        try {
            jellyfin::forgetLogin();
        } catch (const jellyfin::Error& error) {
            message = error.what();
            dirty = true;
            return;
        }
        run(Operation::SignOut, "Signing out…", [connection = session](Reply&) {
            jellyfin::signOut(connection);
        });
        if (!job.valid())
            clearSession("Signed out on this Switch. Jellyfin could not confirm session revocation.");
    }

    void loadItems()
    {
        itemPage = {};
        run(Operation::Browse, folders.back().query.empty() ? "Loading titles…" : "Searching Jellyfin…",
            [connection = session, folder = folders.back(), limit = pageSize](Reply& reply) {
                reply.page = jellyfin::children(connection, folder.id, folder.start, limit, folder.query);
            });
    }

    bool canTurnPage(int direction) const
    {
        if (screen != Screen::Browse || job.valid())
            return false;
        const int start = folders.back().start;
        return direction < 0 ? start > 0 : start + pageSize < itemPage.total;
    }

    void turnPage(int direction)
    {
        if (!canTurnPage(direction))
            return;
        folders.back().start = std::max(0, folders.back().start + direction * pageSize);
        restoreItem.clear();
        loadItems();
    }

    void search(std::string query)
    {
        const auto begin = query.find_first_not_of(" \t\r\n");
        if (begin == std::string::npos)
            query.clear();
        else
            query = query.substr(begin, query.find_last_not_of(" \t\r\n") - begin + 1);

        auto& folder = folders.back();
        if (query == folder.query)
            return;
        if (folder.query.empty())
            folder.unfilteredStart = folder.start;
        folder.start = query.empty() ? folder.unfilteredStart : 0;
        folder.query = std::move(query);
        restoreItem.clear();
        loadItems();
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
            restoreItem = folders.back().id;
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
        auto* form = new Box(Axis::COLUMN);
        form->setWidth(780);
        form->setMaxWidthPercentage(100);
        form->setAlignSelf(AlignSelf::CENTER);
        form->setMarginTop(16);
        form->setGap(16);
        body->addView(form);

        auto* intro = cadran::kit::top_card(false);
        form->addView(intro);
        auto* introRow = row(intro);
        introRow->setAlignItems(AlignItems::CENTER);
        introRow->addView(cadran::kit::icon("key", 34, "cadran/teal"));
        auto* introText = new Box(Axis::COLUMN);
        introText->setGap(5);
        introRow->addView(introText);
        introText->addView(cadran::kit::display("Sign in to Jellyfin", 32));
        introText->addView(cadran::kit::label("A hostname uses HTTPS automatically.", 17, "cadran/text2"));

        auto* card = new cadran::Card();
        card->setPadding(8, 12, 8, 12);
        form->addView(card);
        auto* address = cell(card, "server", "Server address", server.empty() ? "Enter host or URL" : server, [this] {
            Application::getPlatform()->getImeManager()->openForText([this](std::string value) {
                try {
                    auto normalized = jellyfin::serverUrl(std::move(value));
                    if (server != normalized)
                        password.reset();
                    server = std::move(normalized);
                } catch (const jellyfin::Error& error) {
                    server.clear();
                    password.reset();
                    showLoginError(error.what(), "server");
                    return;
                }
                message.clear();
                loginError = false;
                dirty = true;
            }, "Jellyfin server address", "Include the port or base path if configured.", 255, server);
        });
        cadran::List::row(address, "server");

        auto* user = new InputCell();
        user->setId("username");
        user->init("Username", username, [this](std::string value) {
            if (value.find_first_not_of(" \t\r\n") == std::string::npos)
                value.clear();
            if (username != value)
                password.reset();
            username = std::move(value);
            message.clear();
            loginError = false;
            dirty = true;
        }, "Enter username", "Use the username for your Jellyfin account.", 128);
        user->detail->setSingleLine(true);
        user->detail->setMaxWidth(500);
        user->addGestureRecognizer(new TapGestureRecognizer(user));
        user->setActionsAvailable(!job.valid());
        cadran::List::row(user, "user");
        card->addView(user);

        const char* passwordValue = !password ? "Enter password" : password->empty() ? "No password" : "••••••••";
        auto* secret = cell(card, "password", "Password", passwordValue, [this] { editPassword(false); });
        cadran::List::row(secret, "key");
        secret->setAccessibilityValue(password && !password->empty() ? "Password entered" : passwordValue);

        auto* actions = row(form);
        auto* submit = button(actions, "sign-in", "Sign in", [this] { signIn(); }, true, true);
        auto* check = button(actions, "check", "Check connection", [this] { checkConnection(); }, false, true);
        cadran::kit::fit_button(submit);
        cadran::kit::fit_button(check);
        cadran::kit::wrap(actions);

        if (!message.empty() || server.starts_with("http://")) {
            const bool insecure = message.empty();
            const bool busy = job.valid();
            const bool connected = !busy && !loginError && !insecure && operation == Operation::Check;
            const char* color = loginError ? "cadran/coral" : connected ? "cadran/teal" : "cadran/text2";
            auto* notice = cadran::kit::card(false, false);
            notice->setAxis(Axis::ROW);
            notice->setAlignItems(AlignItems::CENTER);
            notice->setPadding(12, 16, 12, 16);
            notice->setGap(10);
            form->addView(notice);
            if (busy) {
                auto* spinner = new ProgressSpinner();
                spinner->setId("login-spinner");
                spinner->setDimensions(22, 22);
                notice->addView(spinner);
            } else {
                notice->addView(cadran::kit::icon(loginError ? "alert" : connected ? "check" : "server", 22, color));
            }
            auto* status = cadran::kit::label(insecure ? "Connection checks support HTTP. Sign-in requires HTTPS."
                                                       : message, 17, color);
            status->setShrink(1);
            notice->addView(status);
        }

        if (server.empty() || server.starts_with("http://"))
            preferred = address;
        else if (username.empty())
            preferred = user;
        else
            preferred = password ? static_cast<View*>(submit) : secret;
        if (loginFocus)
            preferred = form->getView(std::exchange(loginFocus, nullptr));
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
        if (!saveWarning.empty())
            label(body, saveWarning);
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
            if (!preferred || item.id == restoreItem)
                preferred = view;
        }
        restoreItem.clear();
    }

    void browseScreen()
    {
        const auto& folder = folders.back();
        if (folders.size() > 1) {
            std::string path = "Libraries";
            for (size_t i = 0; i + 1 < folders.size(); ++i)
                path += "  ›  " + folders[i].title;
            label(body, path, 16)->setSingleLine(true);
        }
        label(body, folder.title, 34)->setSingleLine(true);
        auto* actions = row(body);
        button(actions, "back", "Back", [this] { back(); });
        auto* searchButton = button(actions, "search", folder.query.empty() ? "Search" : "Edit search", [this] {
            Application::getPlatform()->getImeManager()->openForText([this](std::string query) {
                search(std::move(query));
            }, "Search " + folders.back().title, "Search by title in this folder and its subfolders.",
            96, folders.back().query);
        });
        if (!folder.query.empty())
            button(actions, "clear-search", "Clear search", [this] { search({}); });
        if (loadFailed)
            preferred = button(actions, "retry", "Retry", [this] { loadItems(); }, true);
        if (canTurnPage(-1))
            button(actions, "previous", "L Previous", [this] { turnPage(-1); });
        if (canTurnPage(1))
            button(actions, "next", "R Next", [this] { turnPage(1); });
        if (!folder.query.empty())
            label(body, "Results for “" + folder.query + "”", 18)->setSingleLine(true);
        if (!message.empty())
            label(body, message);
        if (itemPage.items.empty()) {
            if (!job.valid() && !loadFailed) {
                label(body, folder.query.empty() ? "There are no titles on this page." : "No titles matched your search.");
                preferred = searchButton;
            }
            return;
        }

        label(body, std::to_string(folder.start + 1) + "–" +
                    std::to_string(folder.start + static_cast<int>(itemPage.items.size())) +
                    " of " + std::to_string(itemPage.total) + " titles", 18);
        auto* list = scroll();
        list->setGap(PosterGallery::Gap);
        posters.setViewport(static_cast<ScrollingFrame*>(list->getParent()));
        Box* posterRow = nullptr;
        for (size_t i = 0; i < itemPage.items.size(); ++i) {
            if (i % PosterGallery::Columns == 0)
                posterRow = row(list);
            const auto& item = itemPage.items[i];
            const auto kind = itemKind(item);
            const auto detail = item.year ? kind + "  ·  " + std::to_string(item.year) : kind;
            auto* view = posters.add(posterRow, item, detail, [this, item](View*) {
                if (!job.valid()) {
                    if (item.folder)
                        openFolder(item);
                    else {
                        selected = item;
                        screen = Screen::Details;
                        dirty = true;
                    }
                }
                return true;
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
            dialog->addButton("Sign out", [this] { signOut(); });
            dialog->open();
        });
        if (!message.empty())
            label(body, message);
    }

    void render()
    {
        dirty = false;
        preferred = nullptr;
        posters.resetViews();
        body->clearViews();
        switch (screen) {
            case Screen::Login: loginScreen(); break;
            case Screen::Home: homeScreen(); break;
            case Screen::Browse: browseScreen(); break;
            case Screen::Details: detailsScreen(); break;
            case Screen::Settings: settingsScreen(); break;
        }
        frame->setActionAvailable(BUTTON_B, !job.valid() && screen != Screen::Login && screen != Screen::Home);
        frame->setActionAvailable(BUTTON_LB, canTurnPage(-1));
        frame->setActionAvailable(BUTTON_RB, canTurnPage(1));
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
