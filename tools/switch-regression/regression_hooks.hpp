#pragma once
#include <nlohmann/json.hpp>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <filesystem>
#include <curl/curl.h>
#include <switch.h>

inline constexpr char RegressionRoot[]="sdmc:/switch/jellyfin_nx/regression-app";
inline nlohmann::json regressionRead(const std::string& name) {
    std::ifstream input(std::string(RegressionRoot)+"/"+name);
    auto data=nlohmann::json::parse(input,nullptr,false);
    return data.is_discarded()?nlohmann::json::object():data;
}
inline void regressionTrace(nlohmann::json row) {
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    row["steady_ms"]=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const auto data=row.dump();
    auto* file=std::fopen((std::string(RegressionRoot)+"/events.jsonl").c_str(),"ab");
    if(file) { std::fprintf(file,"%s\n",data.c_str());std::fclose(file); }
}
inline std::string regressionPairKey() {
    static const auto key=regressionRead("private-control.json").value("pairingKey","");
    if(key.size()!=32)throw std::runtime_error("Missing private regression pairing key");
    return key;
}
inline CURLcode regressionTlsContext(CURL*,void* context,void*) {
    std::ifstream input("romfs:/regression-ca.der",std::ios::binary);
    const std::string cert((std::istreambuf_iterator<char>(input)),{});
    if(cert.empty())return CURLE_SSL_CACERT_BADFILE;
    const auto result=sslContextImportServerPki(static_cast<SslContext*>(context),cert.data(),cert.size(),SslCertificateFormat_Der,nullptr);
    regressionTrace({{"event","tls_import"},{"result",result},{"bytes",cert.size()}});
    return R_SUCCEEDED(result)?CURLE_OK:CURLE_SSL_CACERT_BADFILE;
}
inline std::string regressionTail(const char* name) {
    std::ifstream file(std::string(RegressionRoot)+"/"+name,std::ios::binary);
    file.seekg(0,std::ios::end);const auto size=file.tellg();
    if(size<0)return {};
    if(size>262144)file.seekg(size-std::streamoff(262144));
    else file.seekg(0);
    return std::string((std::istreambuf_iterator<char>(file)),{});
}
inline nlohmann::json regressionNetwork() {
    bool enabled=false;const auto radio=nifmIsWirelessCommunicationEnabled(&enabled);
    NifmInternetConnectionType type{};u32 strength=0;NifmInternetConnectionStatus status{};
    const auto result=nifmGetInternetConnectionStatus(&type,&strength,&status);
    return {{"wireless_enabled",enabled},{"radio_result",radio},{"status_result",result},
            {"connection_type",int(type)},{"connection_status",int(status)}};
}
inline nlohmann::json regressionFiles() {
    auto rows=nlohmann::json::array();
    std::error_code error;
    for(const auto& f:std::filesystem::directory_iterator(std::string(RegressionRoot)+"/downloads",error)) {
        if(f.is_regular_file())rows.push_back({{"name",f.path().filename().string()},{"bytes",f.file_size()}});
    }
    return rows;
}
