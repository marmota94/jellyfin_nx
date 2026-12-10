    nlohmann::json regressionSnapshot()
    {
        nlohmann::json snapshot={{"title",video?selected.name:music?music->currentTrack().name:""},
            {"active",video!=nullptr||music!=nullptr},{"paused",video?video->isPaused():music?music->isPaused():false},
            {"position",video?video->position():music?music->position():0.0},
            {"duration",video?videoDuration():music?music->currentTrack().runtimeSeconds:0.0},
            {"screen",int(screen)},{"job_busy",job.valid()},{"download_busy",downloadJob.valid()},
            {"download_bytes",downloadProgress?downloadProgress->received.load():0},
            {"deferred",remotePending.size()},{"loop_ticks",regressionTicks},{"message",message},{"download_notice",downloadNotice}};
        if(music) {
            snapshot["music_item"]=music->currentTrack().id;
            if(auto* lyric=dynamic_cast<Label*>(music->getView("music-current-lyric")))snapshot["lyric"]=lyric->getFullText();
            if(auto* status=dynamic_cast<Label*>(music->getView("music-status")))snapshot["music_status"]=status->getFullText();
        }
        return snapshot;
    }

    void regressionAction(const nlohmann::json& action)
    {
        const auto type=action.value("action","");
        regressionTrace({{"event","test_action"},{"action",type},{"sequence",action.value("sequence",0)}});
        try {
            if(type=="snapshot") {
                regressionTrace({{"event","snapshot"},{"status",regressionSnapshot()},{"files",regressionFiles()},
                    {"pending",ClientState::pending(session)},{"network",regressionNetwork()}});
            } else if(type=="download") {
                selected={};selected.id=action.at("item");selected.name=action.at("name");selected.type="Video";selected.runtimeSeconds=180;
                startDownload();
            } else if(type=="play_offline") {
                playOffline(action.at("name"));
            } else if(type=="seek") {
                if(video)seekVideo(action.at("seconds"));
                if(music)music->seekTo(action.at("seconds"));
            } else if(type=="stop") {
                if(video||music)back();
            } else if(type=="delete") {
                const std::string name=action.at("name");
                jellyfin::deleteDownload(name);ClientState::eraseDownload(name);
                regressionTrace({{"event","deleted"},{"name",name},{"pending",ClientState::pending(session)}});
            } else if(type=="wireless") {
                const auto init=nifmInitialize(NifmServiceType_User);
                const auto result=R_SUCCEEDED(init)?nifmSetWirelessCommunicationEnabled(action.value("enabled",true)):init;
                NifmInternetConnectionType connection{};u32 strength=0;NifmInternetConnectionStatus status{};
                const auto statusResult=nifmGetInternetConnectionStatus(&connection,&strength,&status);
                regressionTrace({{"event","wireless"},{"enabled",action.value("enabled",true)},
                    {"result",result},{"status_result",statusResult},{"connection_status",int(status)},{"network",regressionNetwork()}});
                if(R_SUCCEEDED(init))nifmExit();
            } else if(type=="schedule") {
                regressionSchedule=action.at("steps");regressionEpoch=std::chrono::steady_clock::now();regressionStep=0;
            } else if(type=="boot_script") {
                std::ofstream file(std::string(RegressionRoot)+"/boot-script.json");file<<action.at("steps").dump();
            } else if(type=="relaunch") {
                const auto result=envSetNextLoad("sdmc:/switch/jellyfin_nx/jellyfin_regression_app.nro", "sdmc:/switch/jellyfin_nx/jellyfin_regression_app.nro");
                regressionTrace({{"event","relaunch"},{"result",result}});Application::quit();
            } else if(type=="quit") {
                Application::quit();
            } else if(type=="interrupt_when_writing") {
                regressionInterruptBytes=action.value("bytes",4194304ULL);
            } else if(type=="unrelated_part") {
                std::ofstream file(std::string(RegressionRoot)+"/downloads/unrelated-user-file.part");file<<"NX unrelated sentinel\n";
            } else if(type=="hold_poll") {
                regressionPollHold=std::chrono::steady_clock::now()+std::chrono::seconds(action.value("seconds",2));
            } else if(type=="show_pairing") {
                openSettings();settingsPage=SettingsPage::Player;dirty=true;
            } else throw std::runtime_error("Unsupported regression action");
        } catch(const std::exception& error) {
            regressionTrace({{"event","test_action_error"},{"action",type},{"message",error.what()}});
        }
    }

    void regressionTick()
    {
        ++regressionTicks;
        const auto now=std::chrono::steady_clock::now();
        if(!regressionBootLoaded) {
            regressionBootLoaded=true;
            auto script=regressionRead("boot-script.json");
            if(script.is_array()) {regressionSchedule=script;regressionEpoch=now;regressionStep=0;}
        }
        if(regressionSchedule.is_array()&&regressionStep<regressionSchedule.size()) {
            const auto step=regressionSchedule[regressionStep];
            if(std::chrono::duration<double>(now-regressionEpoch).count()>=step.value("at",0.0)) {
                ++regressionStep;regressionAction(step);
            }
        }
        if(regressionInterruptBytes&&downloadProgress&&downloadProgress->received.load()>=regressionInterruptBytes) {
            regressionTrace({{"event","before_abrupt_exit"},{"bytes",downloadProgress->received.load()},{"files",regressionFiles()}});
            std::_Exit(0);
        }
        if(now-regressionSnapshotAt>=std::chrono::seconds(1)) {
            regressionSnapshotAt=now;regressionTrace({{"event","heartbeat"},{"status",regressionSnapshot()}});
        }
    }

    unsigned long regressionTicks=0;
    bool regressionBootLoaded=false;
    unsigned long long regressionInterruptBytes=0;
    nlohmann::json regressionSchedule;
    size_t regressionStep=0;
    std::chrono::steady_clock::time_point regressionEpoch{},regressionSnapshotAt{};
    std::chrono::steady_clock::time_point regressionPollHold{};
