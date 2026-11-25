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
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <utility>

#include "jellyfin.hpp"
#include "localized_error.hpp"
#include "music_player.hpp"
#include "poster_gallery.hpp"
#include "preferences.hpp"
#include "download.hpp"

namespace {
using namespace aurore;

#ifndef JELLYFIN_NX_VERSION
#define JELLYFIN_NX_VERSION "0.1.0"
#endif
constexpr char AppVersion[] = JELLYFIN_NX_VERSION;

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
    if (item.collection == "movies") return "app/movies"_i18n;
    if (item.collection == "tvshows") return "app/tv_series"_i18n;
    if (item.collection == "music") return "app/music"_i18n;
    if (item.collection == "musicvideos") return "app/music_videos"_i18n;
    if (item.collection == "livetv") return "app/live_tv"_i18n;
    if (item.collection == "playlists") return "app/playlists"_i18n;
    if (item.collection == "boxsets" || item.type == "BoxSet") return "app/collection"_i18n;
    if (item.collection == "homevideos") return "app/photos_videos"_i18n;
    if (item.type == "MusicAlbum") return "app/album"_i18n;
    if (item.type == "MusicArtist") return "app/artist"_i18n;
    if (item.type == "CollectionFolder" || item.type == "UserView" || item.type.empty()) return "app/library"_i18n;
    if (item.type == "Movie") return "app/movie"_i18n;
    if (item.type == "Episode") return "app/episode"_i18n;
    if (item.type == "Video") return "app/video"_i18n;
    if (item.type == "MusicVideo") return "app/music_video"_i18n;
    if (item.type == "Audio") return "app/track"_i18n;
    if (item.type == "Season") return "app/season"_i18n;
    if (item.type == "Series") return "app/series"_i18n;
    return item.type;
}

const char* libraryIcon(const jellyfin::Item& item)
{
    if (item.collection == "tvshows" || item.collection == "livetv" || item.name == "Live TV") return "tv";
    if (item.collection == "movies") return "file";
    if (item.collection == "music" || item.collection == "musicvideos") return "activity";
    if (item.collection == "playlists" || item.collection == "boxsets" || item.name == "Playlists") return "list";
    return "folder";
}

std::string fileSize(std::uint64_t bytes)
{
    constexpr std::array units{"B", "KiB", "MiB", "GiB", "TiB"};
    double amount = static_cast<double>(bytes);
    size_t unit = 0;
    while (amount >= 1024 && unit + 1 < units.size()) {
        amount /= 1024;
        ++unit;
    }
    char display[48];
    std::snprintf(display, sizeof(display), unit ? "%.1f %s" : "%.0f %s", amount, units[unit]);
    return display;
}

bool isVideo(const jellyfin::Item& item)
{
    return item.type == "Movie" || item.type == "Episode" || item.type == "Video" || item.type == "MusicVideo";
}

constexpr std::array languageCodes{"auto", "en-US", "es-419"};

enum class Screen { Login, Home, Browse, Details, Music, Settings, About };
enum class Operation { Check, SignIn, Libraries, Browse, Details, SignOut };
enum class SettingsPage { Appearance, Libraries, Account };

struct Reply {
    jellyfin::Session session;
    jellyfin::Page page;
    jellyfin::MediaDetails details;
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
        applyLanguage();
        applyTheme();
        auto* content = new Box(Axis::COLUMN);
        body = new Box(Axis::COLUMN);
        body->setId("jellyfin-screen");
        body->setAccessibilityLabel("Jellyfin NX");
        body->setGrow(1);
        body->setPadding(28, 48, 22, 48);
        body->setGap(16);
        content->addView(body);

        frame = new AppletFrame(content);
        frame->setTitle("Jellyfin NX");
        frame->registerAction("app/back"_i18n, BUTTON_B, [this](View*) {
            back();
            return true;
        });
        frame->registerAction("app/previous_page"_i18n, BUTTON_LB, [this](View*) {
            turnPage(-1);
            return true;
        }, true);
        frame->registerAction("app/next_page"_i18n, BUTTON_RB, [this](View*) {
            turnPage(1);
            return true;
        }, true);
        frame->registerAction(sidebarAction(), BUTTON_Y, [this](View*) {
            toggleSidebar();
            return true;
        });
        if (!networkReady) {
            message = "app/network_unavailable"_i18n;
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
                showLoginError(localizeError(error.what()), "server");
            }
        }
        render();
        Application::pushActivity(new Activity(frame));
    }

    void tick()
    {
        if (job.valid() && job.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            complete(job.get());
        if (homeJob.valid() && homeJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            if (screen == Screen::Home && homeFocus.empty())
                if (auto* focus = Application::getCurrentFocus())
                    homeFocus = focus->getId();
            try {
                auto feed = homeJob.get();
                if (homeToken == session.token)
                    dashboard = std::move(feed);
            } catch (const std::exception&) {
                if (homeToken == session.token)
                    dashboardNotice = "app/shelves_failed"_i18n;
            }
            if (homeToken != session.token && !session.token.empty() && !libraryPage.items.empty())
                loadDashboard();
            if (screen == Screen::Home)
                dirty = true;
        }
        if (dirty) {
            const auto activities = Application::getActivitiesStack();
            if (!activities.empty() && activities.back()->getContentView() == frame)
                render();
        }
        if (!homeJob.valid() || !job.valid())
            posters.tick(session);
        updateBackdrop();
        updateDownload();
        if (music)
            music->tick();
    }

    void wait()
    {
        if (downloadJob.valid()) {
            downloadProgress->cancelled = true;
            downloadJob.wait();
        }
        if (job.valid())
            job.wait();
        if (homeJob.valid())
            homeJob.wait();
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
    Preferences preferences = Preferences::load();
    std::optional<NVGcolor> backgroundTint;
    SettingsPage settingsPage = SettingsPage::Appearance;
    std::string settingsFocus;
    std::string detailsFocus;
    std::string server;
    std::string username;
    std::optional<std::string> password;
    const char* loginFocus = nullptr;
    bool loginError = false;
    std::string message;
    std::string saveWarning;
    jellyfin::Session session;
    jellyfin::Page libraryPage;
    std::future<jellyfin::HomeFeed> homeJob;
    std::optional<jellyfin::HomeFeed> dashboard;
    std::string homeToken;
    std::string dashboardNotice;
    std::string homeFocus;
    Label* railCaption = nullptr;
    std::string selectedHomeTile;
    jellyfin::Page itemPage;
    jellyfin::Item selected;
    std::optional<jellyfin::MediaDetails> media;
    size_t mediaVersion = 0;
    bool showMediaDetails = false;
    std::future<std::string> downloadJob;
    std::shared_ptr<jellyfin::DownloadProgress> downloadProgress;
    std::string downloadTitle;
    std::string downloadNotice;
    Label* downloadLabel = nullptr;
    std::vector<Folder> folders;
    std::string restoreItem;
    PosterGallery posters;
    MusicPlayer* music = nullptr;

    void applyLanguage()
    {
        auto language = preferences.language;
        if (language == "auto") {
            const auto system = localeFromSystem(Application::getLocale());
            language = system == "es" || system == "es-419" ? "es-419" : "en-US";
        }
        loadTranslations(language);
    }

    void applyTheme()
    {
        Theme::reset();
        if (preferences.theme == 0)
            (void)Theme::load("name = Black\ninherit = dark\nbackground = #141414\nsurface = #202020\n");
        if (preferences.theme == 2)
            (void)Theme::load("name = AMOLED\ninherit = dark\nbackground = #000000\nsurface = #101010\n");
        if (preferences.theme == 3)
            (void)Theme::load("name = Cinema Red\ninherit = dark\nbackground = #101010\nsurface = #1c1c1c\naccent = #ff5263\n");
        Application::getPlatform()->setThemeVariant(preferences.theme == 1 ? ThemeVariant::LIGHT : ThemeVariant::DARK);
    }

    void preserveFocus()
    {
        const auto activities = Application::getActivitiesStack();
        if (activities.empty() || activities.back()->getContentView() != frame)
            return;
        if (auto* focus = Application::getCurrentFocus()) {
            if (screen == Screen::Home)
                homeFocus = focus->getId();
            else if (screen == Screen::Browse)
                restoreItem = focus->getId().starts_with("item-") ? focus->getId().substr(5) : "";
            else if (screen == Screen::Details)
                detailsFocus = focus->getId();
            else if (screen == Screen::Settings)
                settingsFocus = focus->getId();
        }
    }

    std::string sidebarAction() const
    {
        return preferences.sidebarCollapsed ? "app/expand_sidebar"_i18n : "app/collapse_sidebar"_i18n;
    }

    void toggleSidebar()
    {
        if (screen != Screen::Home || job.valid())
            return;
        preserveFocus();
        preferences.sidebarCollapsed = !preferences.sidebarCollapsed;
        savePreferences();
        dirty = true;
    }

    void updateBackdrop()
    {
        auto tint = preferences.posterColors && (screen == Screen::Home || screen == Screen::Browse)
            ? posters.focusColor(Application::getCurrentFocus()) : std::nullopt;
        if (!tint) {
            if (backgroundTint) {
                body->setBackground(ViewBackground::NONE);
                body->invalidate();
            }
        } else if (!backgroundTint || tint->r != backgroundTint->r || tint->g != backgroundTint->g ||
                   tint->b != backgroundTint->b) {
            auto base = Application::getTheme().getColor("aurore/background");
            const float strength = preferences.theme == 1 ? 0.12f : 0.19f;
            body->setBackgroundColor(nvgRGBf(std::lerp(base.r, tint->r, strength),
                std::lerp(base.g, tint->g, strength), std::lerp(base.b, tint->b, strength)));
            body->invalidate();
        }
        backgroundTint = tint;
    }

    void startDownload()
    {
        if (downloadJob.valid())
            return;
        auto progress = std::make_shared<jellyfin::DownloadProgress>();
        downloadTitle = selected.name;
        downloadNotice.clear();
        try {
            downloadJob = std::async(std::launch::async, [connection = session, item = selected, progress] {
                return jellyfin::download(connection, item, *progress);
            });
            downloadProgress = std::move(progress);
        } catch (const std::exception&) {
            downloadNotice = "app/download_start_failed"_i18n;
        }
        dirty = true;
    }

    void updateDownload()
    {
        if (!downloadJob.valid())
            return;
        if (downloadJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            try {
                const auto path = downloadJob.get();
                if (!session.token.empty())
                    downloadNotice = getStr("app/saved_download", path.substr(path.find_last_of('/') + 1));
            } catch (const jellyfin::Error& error) {
                if (!session.token.empty())
                    downloadNotice = localizeError(error.what());
            } catch (const std::exception&) {
                if (!session.token.empty())
                    downloadNotice = "app/download_failed"_i18n;
            }
            downloadProgress.reset();
            if (screen != Screen::Music) {
                preserveFocus();
                dirty = true;
            }
        } else if (downloadLabel) {
            const auto received = downloadProgress->received.load();
            const auto total = downloadProgress->total.load();
            auto status = downloadProgress->cancelled ? "app/download_cancelling"_i18n :
                getStr("app/download_progress", downloadTitle, fileSize(received));
            if (total && !downloadProgress->cancelled)
                status += " / " + fileSize(total);
            if (downloadLabel->getFullText() != status)
                downloadLabel->setText(status);
        }
    }

    template <class Work>
    void run(Operation kind, std::string pending, Work work)
    {
        if (!networkReady || job.valid())
            return;
        try {
            job = std::async(std::launch::async, [work = std::move(work)] {
                Reply reply;
                try {
                    work(reply);
                } catch (const jellyfin::Error& error) {
                    reply.error = localizeError(error.what());
                    reply.status = error.status;
                } catch (const std::exception&) {
                    reply.error = "app/response_failed"_i18n;
                }
                return reply;
            });
            operation = kind;
            message = std::move(pending);
            loginError = false;
            loadFailed = false;
        } catch (const std::exception&) {
            message = "app/request_failed"_i18n;
            loginError = screen == Screen::Login;
            loadFailed = kind == Operation::Browse || kind == Operation::Libraries;
        }
        dirty = true;
    }

    void complete(Reply reply)
    {
        if (screen == Screen::Settings && operation == Operation::Check)
            preserveFocus();
        dirty = true;
        message.clear();
        if (operation == Operation::SignOut) {
            clearSession(reply.error.empty() || reply.status == 401 ? "app/signed_out"_i18n
                : "app/signout_unconfirmed"_i18n);
            return;
        }
        if (!reply.error.empty()) {
            if (reply.status == 401 && (operation == Operation::Libraries || operation == Operation::Browse ||
                                        operation == Operation::Details)) {
                try {
                    jellyfin::forgetLogin();
                    clearSession("app/session_expired"_i18n);
                } catch (const jellyfin::Error&) {
                    clearSession("app/expired_local"_i18n);
                }
                return;
            }
            loadFailed = operation == Operation::Browse || operation == Operation::Libraries;
            const bool denied = operation == Operation::SignIn && (reply.status == 401 || reply.status == 403);
            message = denied
                ? "app/sign_in_denied"_i18n
                : std::move(reply.error);
            if (screen == Screen::Login) {
                loginError = true;
                loginFocus = denied ? "password" : "server";
            }
            return;
        }

        switch (operation) {
            case Operation::Check:
                message = "app/connection_ok"_i18n;
                break;
            case Operation::SignIn:
                session = std::move(reply.session);
                try {
                    jellyfin::saveLogin(session, username);
                } catch (const jellyfin::Error&) {
                    saveWarning = "app/login_save_failed"_i18n;
                }
                screen = Screen::Home;
                loadLibraries();
                break;
            case Operation::Libraries:
                libraryPage = std::move(reply.page);
                loadDashboard();
                break;
            case Operation::Browse:
                itemPage = std::move(reply.page);
                break;
            case Operation::Details:
                media = std::move(reply.details);
                break;
            case Operation::SignOut:
                break;
        }
    }

    void clearSession(const std::string& notice)
    {
        if (downloadJob.valid())
            downloadProgress->cancelled = true;
        session = {};
        settingsPage = SettingsPage::Appearance;
        settingsFocus.clear();
        downloadNotice.clear();
        username.clear();
        password.reset();
        saveWarning.clear();
        loginFocus = nullptr;
        loginError = false;
        folders.clear();
        libraryPage = {};
        dashboard.reset();
        dashboardNotice.clear();
        homeFocus.clear();
        selectedHomeTile.clear();
        itemPage = {};
        selected = {};
        media.reset();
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
            showLoginError("app/server_needed"_i18n, "server");
            return;
        }
        run(Operation::Check, "app/checking_connection"_i18n, [address = server](Reply&) {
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
        }, "app/password_prompt"_i18n, "app/password_hint"_i18n, 256);
    }

    void signIn()
    {
        if (server.empty()) {
            showLoginError("app/server_missing"_i18n, "server");
        } else if (!server.starts_with("https://")) {
            showLoginError("app/https_required"_i18n, "server");
        } else if (username.empty()) {
            showLoginError("app/username_missing"_i18n, "username");
        } else if (!password) {
            editPassword(true);
        } else {
            auto credential = std::exchange(password, std::nullopt);
            run(Operation::SignIn, "app/signing_in"_i18n,
                [address = server, device = deviceId, user = username, secret = std::move(*credential)](Reply& reply) {
                    reply.session = jellyfin::signIn(address, device, user, secret);
                });
        }
    }

    void loadLibraries()
    {
        run(Operation::Libraries, "app/loading_libraries"_i18n, [connection = session](Reply& reply) {
            reply.page = jellyfin::libraries(connection);
        });
    }

    void loadDashboard()
    {
        if (homeJob.valid())
            return;
        dashboardNotice.clear();
        try {
            homeToken = session.token;
            homeJob = std::async(std::launch::async, [connection = session] {
                return jellyfin::homeFeed(connection);
            });
        } catch (const std::exception&) {
            dashboardNotice = "app/shelves_failed"_i18n;
        }
    }

    void signOut()
    {
        try {
            jellyfin::forgetLogin();
        } catch (const jellyfin::Error& error) {
            message = localizeError(error.what());
            dirty = true;
            return;
        }
        run(Operation::SignOut, "app/signing_out"_i18n, [connection = session](Reply&) {
            jellyfin::signOut(connection);
        });
        if (!job.valid())
            clearSession("app/signout_unconfirmed"_i18n);
    }

    void loadItems()
    {
        itemPage = {};
        run(Operation::Browse, folders.back().query.empty() ? "app/loading_titles"_i18n : "app/searching"_i18n,
            [connection = session, folder = folders.back(), limit = preferences.pageSize](Reply& reply) {
                reply.page = jellyfin::children(connection, folder.id, folder.start, limit, folder.query);
            });
    }

    bool canTurnPage(int direction) const
    {
        if (screen != Screen::Browse || job.valid())
            return false;
        const int start = folders.back().start;
        return direction < 0 ? start > 0 : start + preferences.pageSize < itemPage.total;
    }

    void turnPage(int direction)
    {
        if (!canTurnPage(direction))
            return;
        folders.back().start = std::max(0, folders.back().start + direction * preferences.pageSize);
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

    void openTitle(const jellyfin::Item& item)
    {
        if (item.folder) {
            openFolder(item);
        } else {
            selected = item;
            detailsFocus.clear();
            media.reset();
            mediaVersion = 0;
            showMediaDetails = false;
            screen = Screen::Details;
            dirty = true;
            if (isVideo(item))
                loadDetails();
        }
    }

    void loadDetails()
    {
        run(Operation::Details, "app/loading_details"_i18n, [connection = session, item = selected](Reply& reply) {
            reply.details = jellyfin::mediaDetails(connection, item);
        });
    }

    void back()
    {
        if (job.valid())
            return;
        message.clear();
        dirty = true;
        if (screen == Screen::Music) {
            if (music)
                music->stop();
            screen = Screen::Details;
            detailsFocus = "play-music";
        } else if (screen == Screen::Details) {
            if (folders.empty()) {
                homeFocus = std::exchange(selectedHomeTile, {});
                screen = Screen::Home;
            } else {
                restoreItem = selected.id;
                screen = Screen::Browse;
            }
        } else if (screen == Screen::Settings || screen == Screen::About) {
            homeFocus = screen == Screen::Settings ? "settings" : "about";
            screen = Screen::Home;
        } else if (screen == Screen::Browse) {
            restoreItem = folders.back().id;
            folders.pop_back();
            if (folders.empty()) {
                homeFocus = selectedHomeTile.empty() ? "library-" + restoreItem : std::exchange(selectedHomeTile, {});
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

    Box* scroll(Box* parent, ScrollingBehavior behavior = ScrollingBehavior::CENTERED)
    {
        auto* viewport = new ScrollingFrame();
        viewport->setGrow(1);
        viewport->setShrink(1);
        viewport->setScrollingBehavior(behavior);
        auto* list = new Box(Axis::COLUMN);
        list->setGap(10);
        list->setPadding(8, 12, 12, 8);
        viewport->setContentView(list);
        parent->addView(viewport);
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
        introText->addView(cadran::kit::display("app/login_title"_i18n, 32));
        introText->addView(cadran::kit::label("app/https_default"_i18n, 17, "cadran/text2"));

        auto* card = new cadran::Card();
        card->setPadding(8, 12, 8, 12);
        form->addView(card);
        auto* address = cell(card, "server", "app/server_address"_i18n, server.empty() ? "app/enter_host"_i18n : server, [this] {
            Application::getPlatform()->getImeManager()->openForText([this](std::string value) {
                try {
                    auto normalized = jellyfin::serverUrl(std::move(value));
                    if (server != normalized)
                        password.reset();
                    server = std::move(normalized);
                } catch (const jellyfin::Error& error) {
                    server.clear();
                    password.reset();
                    showLoginError(localizeError(error.what()), "server");
                    return;
                }
                message.clear();
                loginError = false;
                dirty = true;
            }, "app/server_prompt"_i18n, "app/server_hint"_i18n, 255, server);
        });
        cadran::List::row(address, "server");

        auto* user = new InputCell();
        user->setId("username");
        user->init("app/username"_i18n, username, [this](std::string value) {
            if (value.find_first_not_of(" \t\r\n") == std::string::npos)
                value.clear();
            if (username != value)
                password.reset();
            username = std::move(value);
            message.clear();
            loginError = false;
            dirty = true;
        }, "app/enter_username"_i18n, "app/username_hint"_i18n, 128);
        user->detail->setSingleLine(true);
        user->detail->setMaxWidth(500);
        user->addGestureRecognizer(new TapGestureRecognizer(user));
        user->setActionsAvailable(!job.valid());
        cadran::List::row(user, "user");
        card->addView(user);

        const std::string passwordValue = !password ? "app/enter_password"_i18n : password->empty() ? "app/no_password"_i18n : "••••••••";
        auto* secret = cell(card, "password", "app/password"_i18n, passwordValue, [this] { editPassword(false); });
        cadran::List::row(secret, "key");
        secret->setAccessibilityValue(password && !password->empty() ? "app/password_entered"_i18n : passwordValue);

        auto* actions = row(form);
        auto* submit = button(actions, "sign-in", "app/sign_in"_i18n, [this] { signIn(); }, true, true);
        auto* check = button(actions, "check", "app/check_connection"_i18n, [this] { checkConnection(); }, false, true);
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
            auto* status = cadran::kit::label(insecure ? "app/http_check"_i18n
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

    void homeShelf(Box* column, const char* id, const std::string& title, const std::string& empty,
                   const jellyfin::Shelf& shelf)
    {
        auto* section = new Box(Axis::COLUMN);
        section->setId(std::string("home-shelf-") + id);
        section->setGap(10);
        column->addView(section);
        section->addView(cadran::kit::display(title, 22));

        if (shelf.items.empty()) {
            section->addView(cadran::kit::label(shelf.unavailable ? "app/shelf_unavailable"_i18n : empty,
                                                16, "cadran/text2"));
            return;
        }
        auto* tiles = row(section);
        for (const auto& item : shelf.items) {
            const std::string tileId = std::string("home-") + id + "-" + item.id;
            const auto subtitle = !item.seriesName.empty() ? item.seriesName :
                item.year ? std::to_string(item.year) : itemKind(item);
            auto* tile = posters.add(tiles, item, subtitle, [this, item, tileId](View*) {
                if (!job.valid()) {
                    selectedHomeTile = tileId;
                    openTitle(item);
                }
                return true;
            }, true);
            tile->setId(tileId);
        }
    }

    View* dashboardRailItem(Box* parent, const std::string& id, const std::string& title,
                            const char* icon, std::function<void()> action)
    {
        if (!preferences.sidebarCollapsed) {
            auto* view = cell(parent, id, title, "", std::move(action));
            cadran::List::row(view, icon);
            view->setHeight(38);
            view->title->setFontSize(16);
            return view;
        }

        auto* view = new Box(Axis::ROW);
        view->setId(id);
        view->setHeight(42);
        view->setShrink(0);
        view->setAlignItems(AlignItems::CENTER);
        view->setJustifyContent(JustifyContent::CENTER);
        view->setHighlightCornerRadius(10);
        view->setFocusable(true);
        view->setAccessibilityRole(AccessibilityRole::BUTTON);
        view->setAccessibilityLabel(title);
        view->addView(cadran::kit::icon(icon, 22));
        view->addGestureRecognizer(new TapGestureRecognizer(view));
        view->registerClickAction([this, action = std::move(action)](View*) {
            if (!job.valid())
                action();
            return true;
        });
        view->setActionsAvailable(!job.valid());
        view->getFocusEvent()->subscribe([this, title](View*) {
            if (railCaption)
                railCaption->setText(title);
        });
        view->getFocusLostEvent()->subscribe([this](View*) {
            if (railCaption)
                railCaption->setText("");
        });
        parent->addView(view);
        return view;
    }

    void dashboardProfile(Box* rail)
    {
        auto* profile = row(rail);
        profile->setGap(10);
        if (preferences.sidebarCollapsed)
            profile->setJustifyContent(JustifyContent::CENTER);
        profile->setAlignItems(AlignItems::CENTER);
        auto* avatar = new Image();
        avatar->setId("profile-avatar");
        avatar->setDimensions(42, 42);
        avatar->setCornerRadius(21);
        avatar->setScalingType(ImageScalingType::FILL);
        if (dashboard && PosterGallery::loadImage(avatar, dashboard->avatar)) {
            profile->addView(avatar);
        } else {
            delete avatar;
            auto* fallback = new Box(Axis::COLUMN);
            fallback->setDimensions(42, 42);
            fallback->setShrink(0);
            fallback->setCornerRadius(21);
            fallback->setThemeColor("backgroundColor", "cadran/surf2");
            fallback->setAlignItems(AlignItems::CENTER);
            fallback->setJustifyContent(JustifyContent::CENTER);
            fallback->addView(cadran::kit::icon("user", 23, "cadran/teal"));
            profile->addView(fallback);
        }

        if (preferences.sidebarCollapsed)
            return;

        auto* identity = new Box(Axis::COLUMN);
        identity->setGrow(1);
        identity->setShrink(1);
        profile->addView(identity);
        label(identity, username, 19)->setSingleLine(true);
        auto* serverRow = row(identity);
        serverRow->setGap(5);
        serverRow->setAlignItems(AlignItems::CENTER);
        serverRow->addView(cadran::kit::icon("server", 15, "cadran/text2"));
        const auto address = session.server.substr(session.server.find("://") + 3);
        auto* serverName = label(serverRow, dashboard && !dashboard->serverName.empty() ? dashboard->serverName : address, 15);
        serverName->setShrink(1);
        serverName->setSingleLine(true);
        if (dashboard && !dashboard->serverVersion.empty())
            identity->addView(cadran::kit::label("Jellyfin " + dashboard->serverVersion, 14, "cadran/text2"));
    }

    void homeScreen()
    {
        auto* layout = row(body);
        layout->setGrow(1);
        layout->setAlignItems(AlignItems::STRETCH);
        layout->setGap(24);

        auto* rail = cadran::kit::card(false, false);
        const bool compact = preferences.sidebarCollapsed;
        rail->setId("dashboard-sidebar");
        rail->setAccessibilityLabel("app/dashboard_sidebar"_i18n);
        rail->setWidth(compact ? 74 : 262);
        rail->setShrink(0);
        rail->setPadding(10, compact ? 8 : 12, 12, compact ? 8 : 12);
        rail->setGap(compact ? 5 : 8);
        layout->addView(rail);

        dashboardRailItem(rail, "toggle-sidebar", sidebarAction(),
                          preferences.sidebarCollapsed ? "chevron-right" : "chevron-left",
                          [this] { toggleSidebar(); });
        dashboardProfile(rail);

        if (!compact) {
            auto* title = cadran::kit::label("app/libraries"_i18n, 15, "cadran/text2");
            cadran::kit::set_kicker(title, "app/libraries"_i18n);
            rail->addView(title);
        }
        auto* libraries = scroll(rail, ScrollingBehavior::NATURAL);
        libraries->getParent()->setAccessibilityLabel("app/libraries"_i18n);
        libraries->getParent()->setFocusable(!libraryPage.items.empty());
        libraries->setPadding(4, compact ? 2 : 8, 4, compact ? 2 : 4);
        libraries->setGap(0);
        const auto addLibrary = [this, libraries](const jellyfin::Item& item) {
            auto* tile = dashboardRailItem(libraries, "library-" + item.id, item.name, libraryIcon(item), [this, item] {
                selectedHomeTile.clear();
                openFolder(item);
            });
            if (!preferred || item.id == restoreItem)
                preferred = tile;
        };
        if (preferences.groupLibraries) {
            std::map<std::string, std::vector<const jellyfin::Item*>> groups;
            for (const auto& item : libraryPage.items) {
                const auto kind = itemKind(item);
                groups[kind == "app/library"_i18n ? "app/other_libraries"_i18n : kind].push_back(&item);
            }
            for (const auto& [name, items] : groups) {
                if (!compact)
                    libraries->addView(cadran::kit::label(name, 14, "cadran/text2"));
                for (const auto* item : items)
                    addLibrary(*item);
            }
        } else {
            for (const auto& item : libraryPage.items)
                addLibrary(item);
        }
        restoreItem.clear();

        dashboardRailItem(rail, "settings", "app/settings"_i18n, "settings", [this] {
            message.clear();
            screen = Screen::Settings;
            dirty = true;
        });
        dashboardRailItem(rail, "about", "app/about"_i18n, "info", [this] {
            message.clear();
            screen = Screen::About;
            dirty = true;
        });
        if (!compact)
            rail->addView(cadran::kit::label(std::string("Jellyfin NX  v") + AppVersion, 14, "cadran/text2"));

        auto* dashboardPane = new Box(Axis::COLUMN);
        dashboardPane->setGrow(1);
        dashboardPane->setShrink(1);
        dashboardPane->setGap(12);
        layout->addView(dashboardPane);
        auto* heading = row(dashboardPane);
        heading->setJustifyContent(JustifyContent::SPACE_BETWEEN);
        heading->setAlignItems(AlignItems::CENTER);
        heading->addView(cadran::kit::display("app/home"_i18n, 32));
        if (compact) {
            railCaption = cadran::kit::label("", 17, "cadran/text2");
            railCaption->setId("sidebar-caption");
            railCaption->setGrow(1);
            railCaption->setShrink(1);
            railCaption->setSingleLine(true);
            heading->addView(railCaption);
        }
        button(heading, "refresh", loadFailed ? "app/retry"_i18n : "app/refresh"_i18n, [this] { loadLibraries(); });

        if (!saveWarning.empty())
            label(dashboardPane, saveWarning, 17);
        if (!message.empty())
            label(dashboardPane, message, 17);
        if (!dashboardNotice.empty())
            label(dashboardPane, dashboardNotice, 17);
        if (!dashboard) {
            if (homeJob.valid())
                label(dashboardPane, "app/loading_shelves"_i18n, 17);
            else if (!job.valid() && !loadFailed && dashboardNotice.empty())
                label(dashboardPane, "app/no_titles"_i18n, 17);
        } else {
            dashboardPane->setDefaultFocusedIndex(static_cast<int>(dashboardPane->getChildren().size()));
            auto* shelves = scroll(dashboardPane);
            shelves->getParent()->setAccessibilityLabel("app/home_shelves"_i18n);
            shelves->setPadding(8, 8, 16, 8);
            shelves->setGap(24);
            posters.setViewport(static_cast<ScrollingFrame*>(shelves->getParent()), true);
            homeShelf(shelves, "resume", "app/continue_watching"_i18n, "app/continue_empty"_i18n, dashboard->resume);
            homeShelf(shelves, "recent-movies", "app/recent_movies"_i18n, "app/recent_movies_empty"_i18n, dashboard->movies);
            homeShelf(shelves, "recent-series", "app/recent_series"_i18n, "app/recent_series_empty"_i18n, dashboard->series);
            if (!dashboard->favorites.items.empty() || dashboard->favorites.unavailable)
                homeShelf(shelves, "favorites", "app/favorites"_i18n, "", dashboard->favorites);
        }

        if (!homeFocus.empty()) {
            if (auto* restored = body->getView(homeFocus))
                preferred = restored;
            homeFocus.clear();
        }
    }

    void browseScreen()
    {
        const auto& folder = folders.back();
        if (folders.size() > 1) {
            std::string path = "app/libraries"_i18n;
            for (size_t i = 0; i + 1 < folders.size(); ++i)
                path += "  ›  " + folders[i].title;
            label(body, path, 16)->setSingleLine(true);
        }
        label(body, folder.title, 34)->setSingleLine(true);
        auto* actions = row(body);
        button(actions, "back", "app/back"_i18n, [this] { back(); });
        auto* searchButton = button(actions, "search", folder.query.empty() ? "app/search"_i18n : "app/edit_search"_i18n, [this] {
            Application::getPlatform()->getImeManager()->openForText([this](std::string query) {
                search(std::move(query));
            }, getStr("app/search_folder", folders.back().title), "app/search_hint"_i18n,
            96, folders.back().query);
        });
        if (!folder.query.empty())
            button(actions, "clear-search", "app/clear_search"_i18n, [this] { search({}); });
        if (loadFailed)
            preferred = button(actions, "retry", "app/retry"_i18n, [this] { loadItems(); }, true);
        if (canTurnPage(-1))
            button(actions, "previous", "app/nav_previous"_i18n, [this] { turnPage(-1); });
        if (canTurnPage(1))
            button(actions, "next", "app/nav_next"_i18n, [this] { turnPage(1); });
        if (!folder.query.empty())
            label(body, getStr("app/search_results", folder.query), 18)->setSingleLine(true);
        if (!message.empty())
            label(body, message);
        if (itemPage.items.empty()) {
            if (!job.valid() && !loadFailed) {
                label(body, folder.query.empty() ? "app/empty_page"_i18n : "app/no_matches"_i18n);
                preferred = searchButton;
            }
            return;
        }

        label(body, getStr("app/item_range", folder.start + 1,
                    folder.start + static_cast<int>(itemPage.items.size()), itemPage.total), 18);
        auto* list = scroll(body);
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
                if (!job.valid())
                    openTitle(item);
                return true;
            });
            if (!preferred || item.id == restoreItem)
                preferred = view;
        }
        restoreItem.clear();
    }

    void detailsScreen()
    {
        const bool video = isVideo(selected);
        const bool audio = selected.type == "app/audio"_i18n;
        const auto year = selected.year ? " · " + std::to_string(selected.year) : "";
        if (!video) {
            label(body, selected.name, 34)->setSingleLine(true);
            label(body, itemKind(selected) + year);
            auto* actions = row(body);
            preferred = button(actions, "back", folders.empty() ? "app/back_home"_i18n : "app/back_titles"_i18n, [this] { back(); });
            if (audio) {
                preferred = button(actions, "play-music", "app/play"_i18n, [this] { screen = Screen::Music; dirty = true; }, true);
                downloadButton(actions);
            }
            auto* list = scroll(body, ScrollingBehavior::NATURAL);
            label(list, selected.overview.empty() ? "app/no_description"_i18n : selected.overview);
        } else {
            videoDetails(year);
        }
        const auto focus = std::exchange(detailsFocus, {});
        if (!focus.empty())
            if (auto* restored = body->getView(focus); restored && restored->getDefaultFocus())
                preferred = restored;
    }

    void downloadButton(Box* actions)
    {
        auto* download = button(actions, "download", "app/download_original"_i18n, [this] {
            detailsFocus = "download";
            startDownload();
        });
        if (downloadJob.valid())
            download->setState(ButtonState::DISABLED);
    }

    void videoDetails(const std::string& year)
    {
        auto* hero = cadran::kit::top_card(false);
        hero->setId("detail-hero");
        hero->setPadding(18);
        body->addView(hero);
        auto* heading = row(hero);
        heading->setGap(24);
        heading->setAlignItems(AlignItems::CENTER);
        posters.addArtwork(heading, selected, 138, 194, "detail-poster")->setId("detail-art");

        auto* info = new Box(Axis::COLUMN);
        info->setWidth(0);
        info->setGrow(1);
        info->setGap(10);
        heading->addView(info);

        std::string context = itemKind(selected) + year;
        if (media && media->runtimeMinutes) {
            const int minutes = *media->runtimeMinutes;
            context += minutes >= 60 ? " · " + std::to_string(minutes / 60) + "h " : " · ";
            context += std::to_string(minutes % 60) + "m";
        }
        info->addView(cadran::kit::label(context, 17, "cadran/text2"));
        auto* title = cadran::kit::display(selected.name, 42);
        title->setId("detail-title");
        title->setSingleLine(true);
        title->setShrinkToFit(true);
        title->setShrinkToFitMin(28);
        info->addView(title);
        if (selected.type == "Episode") {
            auto series = media && !media->seriesName.empty() ? media->seriesName : selected.seriesName;
            if (media && (media->seasonNumber || media->episodeNumber)) {
                if (!series.empty())
                    series += " · ";
                if (media->seasonNumber)
                    series += getStr("app/season_number", *media->seasonNumber);
                if (media->episodeNumber)
                    series += getStr(media->seasonNumber ? "app/season_episode" : "app/episode_number", *media->episodeNumber);
            }
            if (!series.empty())
                info->addView(cadran::kit::label(series, 19, "cadran/text2"));
        }
        auto* actions = row(info);
        actions->setMarginTop(8);
        button(actions, "back", "app/back"_i18n, [this] { back(); });
        downloadButton(actions);
        if (media && !media->versions.empty()) {
            const auto& version = media->versions[mediaVersion];
            trackChoice(actions, "audio-language", "app/audio"_i18n, version.audio, preferences.audio, false);
            trackChoice(actions, "subtitle-language", "app/subtitles"_i18n, version.subtitles, preferences.subtitles, true);
        }

        auto* tabs = row(body);
        const auto tab = [this, tabs](const char* id, const std::string& text, bool showMedia) {
            auto* view = button(tabs, id, text, [this, id, showMedia] {
                if (showMediaDetails != showMedia) {
                    showMediaDetails = showMedia;
                    detailsFocus = id;
                    dirty = true;
                }
            }, showMediaDetails == showMedia);
            if (showMediaDetails == showMedia)
                preferred = view;
        };
        tab("details-overview", "app/overview"_i18n, false);
        tab("details-media", "app/media_tracks"_i18n, true);

        auto* list = scroll(body, ScrollingBehavior::NATURAL);
        list->setPadding(2, 12, 12, 2);
        list->getParent()->setAccessibilityLabel(showMediaDetails ? "app/media_tracks_a11y"_i18n : "app/overview_a11y"_i18n);
        if (showMediaDetails) {
            if (media && !media->versions.empty())
                mediaPanel(list);
            else if (media)
                list->addView(cadran::kit::label("app/missing_media_info"_i18n, 19, "cadran/text2"));
        } else {
            auto* panels = row(list);
            panels->setAlignItems(AlignItems::FLEX_START);
            auto* summary = cadran::kit::card(false, true);
            summary->setGap(8);
            panels->addView(summary);
            summary->addView(cadran::kit::display("app/synopsis"_i18n, 23));
            const auto& synopsis = media && !media->overview.empty() ? media->overview : selected.overview;
            summary->addView(cadran::kit::label(synopsis.empty() ?
                (job.valid() ? "app/loading_synopsis"_i18n : "app/no_synopsis"_i18n) : synopsis, 20, "cadran/text2"));
            if (media && !media->cast.empty()) {
                auto* cast = cadran::kit::card(false, false);
                cast->setWidthPercentage(34);
                cast->setGap(8);
                panels->addView(cast);
                cast->addView(cadran::kit::display("app/cast"_i18n, 23));
                for (const auto& actor : media->cast)
                    cast->addView(cadran::kit::label(actor, 18, "cadran/text2"));
            }
        }
        if (!message.empty()) {
            list->addView(cadran::kit::label(message, 18, "cadran/text2"));
            if (!job.valid() && !media)
                button(list, "retry-details", "app/retry_details"_i18n, [this] { loadDetails(); });
        }
    }

    void mediaPanel(Box* list)
    {
        auto* columns = row(list);
        columns->setAlignItems(AlignItems::FLEX_START);
        const auto panel = [columns] {
            auto* card = cadran::kit::card(false, true);
            card->setPadding(14, 16, 16, 16);
            card->setGap(8);
            columns->addView(card);
            return card;
        };
        auto* specs = panel();
        specs->addView(cadran::kit::display("app/media_versions"_i18n, 23));
        const auto& version = media->versions[mediaVersion];
        if (media->versions.size() > 1) {
            std::vector<std::string> names;
            for (const auto& candidate : media->versions)
                names.push_back(candidate.name.empty() ? getStr("app/version_number", names.size() + 1) : candidate.name);
            choice(specs, "media-version", "app/media_version"_i18n, names, mediaVersion, [this](int index) {
                mediaVersion = index;
                detailsFocus = "media-version";
                dirty = true;
            });
        } else if (!version.name.empty() && version.name != selected.name) {
            auto* name = cadran::kit::label(version.name, 16, "cadran/text2");
            name->setSingleLine(true);
            specs->addView(name);
        }
        const auto metric = [this, specs](const std::string& key, const std::string& value) {
            auto* item = row(specs);
            item->setAlignItems(AlignItems::CENTER);
            item->setJustifyContent(JustifyContent::SPACE_BETWEEN);
            item->addView(cadran::kit::label(key, 17, "cadran/text2"));
            item->addView(cadran::kit::label(value.empty() ? "app/unavailable"_i18n : value, 18));
        };
        metric("app/video_codec"_i18n, version.videoCodec);
        metric("app/container"_i18n, version.container);
        metric("app/file_size"_i18n, version.size ? fileSize(version.size) : "");
        trackList(panel(), "app/audio"_i18n, version.audio);
        trackList(panel(), "app/subtitles"_i18n, version.subtitles);
    }

    void choice(Box* parent, const std::string& id, const std::string& title,
                const std::vector<std::string>& options, int current, std::function<void(int)> select)
    {
        auto* view = cell(parent, id, title, options[current],
            [title, options, current, select = std::move(select)] {
                Application::pushActivity(new Activity(new Dropdown(title, options, select, current)));
            });
        view->setAccessibilityLabel(title);
        cadran::List::row(view, "list");
    }

    void savePreferences()
    {
        if (!preferences.save())
            message = "app/prefs_failed"_i18n;
        else if (message == "app/prefs_failed"_i18n)
            message.clear();
    }

    void trackChoice(Box* actions, const std::string& id, const std::string& title,
                     const std::vector<jellyfin::MediaTrack>& tracks, std::string& preference, bool subtitles)
    {
        std::vector<std::string> languages{""};
        std::vector<std::string> options{"app/server_default"_i18n};
        if (subtitles) {
            languages.push_back("off");
            options.push_back("app/off"_i18n);
        }
        for (const auto& track : tracks) {
            if (!track.language.empty() && track.language.size() <= 64 &&
                std::find(languages.begin(), languages.end(), track.language) == languages.end()) {
                languages.push_back(track.language);
                options.push_back(track.language);
            }
        }
        if (!preference.empty() && std::find(languages.begin(), languages.end(), preference) == languages.end()) {
            languages.push_back(preference);
            options.push_back(getStr("app/language_unavailable", preference));
        }
        const int current = std::find(languages.begin(), languages.end(), preference) - languages.begin();
        const std::string heading = subtitles ? "app/preferred_subtitles"_i18n : "app/preferred_audio"_i18n;
        auto* view = button(actions, id, title + " · " + (current == 0 ? "app/default"_i18n : options[current]),
            [this, id, heading, &preference, options, current, languages] {
                auto* picker = new Dropdown(heading, options, [this, id, &preference, languages](int index) {
                    preference = languages[index];
                    detailsFocus = id;
                    savePreferences();
                    dirty = true;
                }, current);
                Application::pushActivity(new Activity(picker));
            });
        view->setMaxWidth(248);
        view->setAccessibilityLabel(heading);
        view->setAccessibilityValue(options[current]);
        if (options.size() == 1)
            view->setState(ButtonState::DISABLED);
    }

    void trackList(Box* list, const std::string& title, const std::vector<jellyfin::MediaTrack>& tracks)
    {
        list->addView(cadran::kit::display(title, 23));
        if (tracks.empty())
            list->addView(cadran::kit::label("app/no_tracks"_i18n, 17, "cadran/text2"));
        for (const auto& track : tracks) {
            const auto language = track.language.empty() ? "app/unknown_language"_i18n : track.language;
            auto description = track.title.empty() || track.title == track.language ? language : track.title + " · " + language;
            if (!track.codec.empty())
                description += " · " + track.codec;
            list->addView(cadran::kit::label(description, 17, "cadran/text2"));
        }
    }

    void settingsToggle(Box* card, const std::string& id, const std::string& title, bool& setting)
    {
        auto* view = new BooleanCell();
        view->setId(id);
        view->init(title, setting, [this, &setting](bool value) {
            setting = value;
            const bool hadNotice = !message.empty();
            savePreferences();
            if (hadNotice || !message.empty()) {
                preserveFocus();
                dirty = true;
            }
        });
        view->addGestureRecognizer(new TapGestureRecognizer(view));
        cadran::List::row(view);
        view->setActionsAvailable(!job.valid());
        card->addView(view);
    }

    void settingsScreen()
    {
        body->addView(cadran::kit::display("app/settings"_i18n, 34));
        auto* layout = row(body);
        layout->setGrow(1);
        layout->setShrink(1);
        layout->setGap(22);
        layout->setAlignItems(AlignItems::STRETCH);

        auto* rail = cadran::kit::card(false, false);
        rail->setId("settings-sidebar");
        rail->setAccessibilityLabel("app/settings"_i18n);
        rail->setWidth(240);
        rail->setShrink(0);
        rail->setPadding(12);
        rail->setGap(6);
        layout->addView(rail);
        std::string pageTitle;
        const auto category = [this, rail, &pageTitle](SettingsPage page, const char* id,
                                                       const std::string& title, const char* icon) {
            auto* entry = cell(rail, id, title, "", [this, page, id] {
                if (settingsPage != page) {
                    settingsPage = page;
                    settingsFocus = id;
                    message.clear();
                    dirty = true;
                }
            });
            cadran::List::row(entry, icon);
            entry->setHeight(52);
            if (settingsPage == page) {
                entry->setThemeColor("backgroundColor", "cadran/surf2");
                entry->setCornerRadius(10);
                entry->title->setThemeColor("textColor", "cadran/teal");
                pageTitle = title;
                preferred = entry;
            }
        };
        category(SettingsPage::Appearance, "settings-appearance", "app/settings_appearance"_i18n, "palette");
        category(SettingsPage::Libraries, "settings-libraries", "app/libraries"_i18n, "folder");
        category(SettingsPage::Account, "settings-account", "app/settings_account"_i18n, "user");
        auto* spacer = new Box(Axis::COLUMN);
        spacer->setGrow(1);
        rail->addView(spacer);
        button(rail, "back", "app/back"_i18n, [this] { back(); });

        auto* pane = new Box(Axis::COLUMN);
        pane->setWidth(0);
        pane->setGrow(1);
        pane->setGap(12);
        layout->addView(pane);
        pane->addView(cadran::kit::display(pageTitle, 26));
        auto* settings = scroll(pane, ScrollingBehavior::NATURAL);
        settings->getParent()->setAccessibilityLabel(pageTitle);
        settings->setPadding(2, 10, 10, 2);
        auto* card = cadran::kit::card(false, false);
        card->setPadding(16);
        card->setGap(6);
        settings->addView(card);

        switch (settingsPage) {
            case SettingsPage::Appearance: {
                const auto localeIndex = std::ranges::find(languageCodes, preferences.language) - languageCodes.begin();
                choice(card, "app-language", "app/app_language"_i18n,
                       {"app/system_language"_i18n, "English", "Español"}, localeIndex, [this](int index) {
                    preferences.language = languageCodes[index];
                    settingsFocus = "app-language";
                    message.clear();
                    applyLanguage();
                    savePreferences();
                    dirty = true;
                });
                choice(card, "theme", "app/theme"_i18n, {"app/theme_black"_i18n, "app/theme_white"_i18n,
                        "app/theme_amoled"_i18n, "app/theme_cinema"_i18n}, preferences.theme, [this](int index) {
                    preferences.theme = index;
                    settingsFocus = "theme";
                    applyTheme();
                    savePreferences();
                    dirty = true;
                });
                settingsToggle(card, "poster-colors", "app/poster_colors"_i18n, preferences.posterColors);
                break;
            }
            case SettingsPage::Libraries: {
                auto* pageSize = cell(card, "page-size", "app/titles_per_page"_i18n, std::to_string(preferences.pageSize), [this] {
                    preferences.pageSize = preferences.pageSize == 30 ? 50 : preferences.pageSize == 50 ? 100 : 30;
                    settingsFocus = "page-size";
                    savePreferences();
                    dirty = true;
                });
                cadran::List::row(pageSize, "list");
                settingsToggle(card, "group-libraries", "app/group_libraries"_i18n, preferences.groupLibraries);
                break;
            }
            case SettingsPage::Account: {
                card->addView(cadran::kit::display(getStr("app/signed_in_as", username), 24));
                card->addView(cadran::kit::label(session.server, 18, "cadran/text2"));
                auto* actions = row(card);
                actions->setMarginTop(10);
                button(actions, "check", "app/check_connection"_i18n, [this] {
                    settingsFocus = "check";
                    checkConnection();
                });
                button(actions, "sign-out", "app/sign_out"_i18n, [this] {
                    auto* dialog = new Dialog("app/confirm_signout"_i18n);
                    dialog->addButton("app/cancel"_i18n, [] {});
                    dialog->addButton("app/sign_out"_i18n, [this] { signOut(); });
                    dialog->open();
                });
                break;
            }
        }
        if (!message.empty())
            label(settings, message);
        const auto focus = std::exchange(settingsFocus, {});
        if (!focus.empty())
            if (auto* restored = body->getView(focus))
                preferred = restored;
    }

    void aboutScreen()
    {
        body->addView(cadran::kit::display("app/about_title"_i18n, 34));
        auto* card = cadran::kit::top_card(false);
        card->setGap(10);
        body->addView(card);
        card->addView(cadran::kit::kicker("info", "app/homebrew"_i18n));
        card->addView(cadran::kit::display(std::string("Jellyfin NX  v") + AppVersion, 24));
        card->addView(cadran::kit::label("app/about_description"_i18n, 18));
        if (dashboard && !dashboard->serverVersion.empty())
            card->addView(cadran::kit::label(getStr("app/connected_version", dashboard->serverVersion), 17, "cadran/text2"));
        preferred = button(row(body), "back", "app/back_home"_i18n, [this] { back(); });
    }

    void render()
    {
        dirty = false;
        preferred = nullptr;
        music = nullptr;
        downloadLabel = nullptr;
        railCaption = nullptr;
        posters.resetViews();
        body->clearViews();
        if (screen == Screen::Home)
            body->setPadding(16, 32, 16, 32);
        else
            body->setPadding(28, 48, 22, 48);
        switch (screen) {
            case Screen::Login: loginScreen(); break;
            case Screen::Home: homeScreen(); break;
            case Screen::Browse: browseScreen(); break;
            case Screen::Details: detailsScreen(); break;
            case Screen::Music:
                music = new MusicPlayer(session, selected);
                music->setGrow(1);
                body->addView(music);
                preferred = music->getDefaultFocus();
                break;
            case Screen::Settings: settingsScreen(); break;
            case Screen::About: aboutScreen(); break;
        }
        if (!session.token.empty() && screen != Screen::Music && (downloadJob.valid() || !downloadNotice.empty())) {
            auto* status = row(body);
            status->setAlignItems(AlignItems::CENTER);
            downloadLabel = label(status, downloadJob.valid() ? "app/download_starting"_i18n : downloadNotice, 16);
            downloadLabel->setGrow(1);
            downloadLabel->setShrink(1);
            downloadLabel->setSingleLine(true);
            button(status, "download-action", downloadJob.valid() ? "app/download_cancel"_i18n : "app/dismiss"_i18n, [this] {
                if (downloadJob.valid()) {
                    downloadProgress->cancelled = true;
                } else {
                    downloadNotice.clear();
                    dirty = true;
                }
            });
        }
        frame->updateActionHint(BUTTON_B, "app/back"_i18n);
        frame->updateActionHint(BUTTON_LB, "app/previous_page"_i18n);
        frame->updateActionHint(BUTTON_RB, "app/next_page"_i18n);
        frame->updateActionHint(BUTTON_START, "hints/exit"_i18n);
        frame->updateActionHint(BUTTON_Y, sidebarAction());
        frame->setActionHidden(BUTTON_Y, screen != Screen::Home);
        frame->setActionAvailable(BUTTON_Y, screen == Screen::Home && !job.valid());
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
