#include "zakurad_module_impl.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "zakurad_c.h"

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

const std::pair<const char*, const char*> kUpgradeKeys[] = {
    {"overwinter", "Overwinter"}, {"sapling", "Sapling"}, {"blossom", "Blossom"},
    {"heartwood", "Heartwood"}, {"canopy", "Canopy"}, {"nu5", "NU5"}, {"nu6", "NU6"},
    {"nu6_1", "\"NU6.1\""}, {"nu6_2", "\"NU6.2\""}, {"nu6_3", "\"NU6.3\""},
    {"nu7", "NU7"}, {"nu8", "NU8"}, {"nu9", "NU9"},
};

std::string takeString(const char* s) {
    std::string out = s ? s : "";
    ZAKURAD_free(s);
    return out;
}

StdLogosResult fail(const std::string& why) { return {false, {}, why}; }

std::string refusal(const std::string& why) { return json{{"ok", false}, {"error", why}}.dump(); }

std::string rpcRefusal(int code, const std::string& why) {
    return json{{"result", nullptr}, {"error", {{"code", code}, {"message", why}}}}.dump();
}

std::string parseHeights(const json& h, const std::string& source,
                         std::vector<std::pair<std::string, uint32_t>>& out) {
    out.clear();
    if (!h.is_object()) return source + " is not a JSON object";
    for (auto it = h.begin(); it != h.end(); ++it) {
        const char* zakuraKey = nullptr;
        for (const auto& [ours, theirs] : kUpgradeKeys)
            if (it.key() == ours) zakuraKey = theirs;
        if (!zakuraKey) return source + ": unknown upgrade " + it.key();
        if (it->is_null()) continue;
        if (!it->is_number_unsigned() || it->get<uint64_t>() > UINT32_MAX)
            return source + ": " + it.key() + " must be a height or null";
        out.emplace_back(zakuraKey, it->get<uint32_t>());
    }
    return "";
}

bool sameType(const json& setting, const json& v) {
    if (setting.is_object()) return v.is_object();
    return setting.is_number() ? v.is_number_integer() : v.is_string();
}

void appendLine(const std::string& path, const std::string& line) {
    std::ofstream f(path, std::ios::app);
    if (f) f << line << '\n';
}

const char* stateName(int state) {
    switch (state) {
        case ZAKURAD_STOPPED:  return "stopped";
        case ZAKURAD_STARTING: return "starting";
        case ZAKURAD_RUNNING:  return "running";
        case ZAKURAD_STOPPING: return "stopping";
        default:               return "failed";
    }
}

std::string tomlString(const std::string& s) {
    std::string out = "\"";
    for (const unsigned char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += static_cast<char>(c); }
        else if (c == '\n') out += "\\n";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20 || c == 0x7f) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf;
        } else out += static_cast<char>(c);
    }
    return out + "\"";
}

const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64Encode(const uint8_t* data, size_t len) {
    std::string out;
    out.reserve((len + 2) / 3 * 4);
    for (size_t i = 0; i < len; i += 3) {
        const uint32_t n = (uint32_t(data[i]) << 16) | (i + 1 < len ? uint32_t(data[i + 1]) << 8 : 0)
                         | (i + 2 < len ? uint32_t(data[i + 2]) : 0);
        out += kB64[(n >> 18) & 63];
        out += kB64[(n >> 12) & 63];
        out += i + 1 < len ? kB64[(n >> 6) & 63] : '=';
        out += i + 2 < len ? kB64[n & 63] : '=';
    }
    return out;
}

bool base64Decode(const std::string& in, std::vector<uint8_t>& out) {
    size_t end = in.size();
    while (end > 0 && in[end - 1] == '=' && in.size() - end < 2) --end;
    if (end % 4 == 1) return false;
    out.clear();
    out.reserve(end / 4 * 3 + 2);
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < end; ++i) {
        const char* p = std::strchr(kB64, in[i]);
        if (!p || !*p) return false;
        acc = (acc << 6) | uint32_t(p - kB64);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(uint8_t((acc >> bits) & 0xff));
        }
    }
    return true;
}

int64_t minRetentionFor(const std::string& network) {
    return network == "regtest" ? 1001 : 10000;
}

}  // namespace

ZakuradModuleImpl::ZakuradModuleImpl() { m_pollThread = std::thread([this] { pollLoop(); }); }

ZakuradModuleImpl::~ZakuradModuleImpl() {
    { std::lock_guard<std::mutex> lock(m_pollMutex); m_pollStop = true; }
    m_pollWake.notify_all();
    if (m_pollThread.joinable()) m_pollThread.join();
    if (m_stopThread.joinable()) m_stopThread.join();
    ZAKURAD_stop();
}

void ZakuradModuleImpl::onContextReady() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_persistDir = instancePersistencePath();
    if (m_persistDir.empty()) return;
    std::error_code ec;
    fs::create_directories(m_persistDir, ec);
    m_logFile = (fs::path(m_persistDir) / "zakurad.log").string();
    std::ifstream f(fs::path(m_persistDir) / "zakurad.json");
    if (f) {
        try { m_config = json::parse(f); } catch (...) { m_config = json::object(); }
        if (!m_config.is_object()) m_config = json::object();
    }
}

void ZakuradModuleImpl::loadRegtest() {
    m_regtestHeights.clear();
    m_regtestError.clear();
    m_regtest = false;
    if (m_persistDir.empty()) return;
    if (m_config.contains("regtest") && m_config["regtest"].is_object()) {
        const json heights = m_config["regtest"].value("activationHeights", json::object());
        if (heights.is_object() && !heights.empty()) {
            m_regtest = true;
            m_regtestError = parseHeights(heights, "activationHeights", m_regtestHeights);
            return;
        }
    }
    const fs::path path = fs::path(m_persistDir) / "regtest.json";
    std::error_code ec;
    m_regtest = fs::exists(path, ec);
    if (!m_regtest) return;
    std::ifstream f(path);
    m_regtestError = parseHeights(json::parse(f, nullptr, false), "regtest.json", m_regtestHeights);
}

bool ZakuradModuleImpl::knownNetwork(const std::string& network) const {
    return network == "mainnet" || network == "testnet" || (network == "regtest" && m_regtest);
}

LogosMap ZakuradModuleImpl::defaultConfig(const std::string& network) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (network == "regtest") loadRegtest();
    return defaultsFor(network);
}

json ZakuradModuleImpl::defaultsFor(const std::string& network) const {
    return knownNetwork(network) ? networkDefaults(network) : json::object();
}

json ZakuradModuleImpl::networkDefaults(const std::string& network) const {
    // Non-colliding default ports relative to Zebra (8233/8232/9067 mainnet, 18233/18232/19067 testnet).
    const char* listen = network == "mainnet" ? "[::]:8234"
                       : network == "testnet" ? "[::]:18234" : "127.0.0.1:28234";
    const char* zakuraListen = network == "mainnet" ? "0.0.0.0:8235"
                             : network == "testnet" ? "0.0.0.0:18235" : "127.0.0.1:28235";
    json d{
        {"cacheDir", m_persistDir.empty() ? "" : (fs::path(m_persistDir) / network).string()},
        {"peersetInitialTargetSize", 25},
        {"listenAddr", listen},
        {"zakuraListenAddr", zakuraListen},
        {"storageMode", "pruned"},
        {"txRetention", minRetentionFor(network)},
        {"p2pStack", "legacy"},
        {"exposeIndexer", ""},
        {"exposeJsonRpc", ""},
        {"logFilter", "info"},
    };
    if (network == "regtest") {
        d["minerAddress"] = "";
        d["activationHeights"] = json::object();
    }
    return d;
}

json ZakuradModuleImpl::settingsFor(const std::string& network) {
    json s = defaultsFor(network);
    if (m_config.contains(network) && m_config[network].is_object())
        for (auto& [k, v] : m_config[network].items())
            if (s.contains(k) && sameType(s[k], v)) s[k] = v;
    return s;
}

LogosMap ZakuradModuleImpl::getConfig(const std::string& network) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (network == "regtest") loadRegtest();
    return settingsFor(network);
}

StdLogosResult ZakuradModuleImpl::configure(const std::string& network, const LogosMap& config) {
    if (!config.is_object()) return fail("config must be an object");
    std::lock_guard<std::mutex> lock(m_mutex);
    if (network == "regtest") loadRegtest();
    const bool declaresRegtest = network == "regtest" && config.contains("activationHeights")
        && config["activationHeights"].is_object() && !config["activationHeights"].empty();
    if (!knownNetwork(network) && !declaresRegtest) return fail("unknown network: " + network);
    const json defaults = networkDefaults(network);
    for (auto& [k, v] : config.items()) {
        if ((k == "minerAddress" || k == "activationHeights") && network != "regtest")
            return fail(k + " is for regtest only");
        if (!defaults.contains(k)) return fail("unknown setting: " + k);
        if (!sameType(defaults[k], v)) return fail("wrong type for " + k);
        if (k == "activationHeights") {
            std::vector<std::pair<std::string, uint32_t>> heights;
            const std::string why = parseHeights(v, k, heights);
            if (!why.empty()) return fail(why);
        }
        if (k == "peersetInitialTargetSize" && v.get<int64_t>() < 1)
            return fail("peersetInitialTargetSize must be at least 1");
        if (k == "storageMode") {
            const std::string m = v.get<std::string>();
            if (m != "pruned" && m != "archive")
                return fail("storageMode must be \"pruned\" or \"archive\"");
        }
        if (k == "txRetention") {
            const int64_t floor = minRetentionFor(network);
            if (v.get<int64_t>() < floor || v.get<int64_t>() > UINT32_MAX)
                return fail("txRetention must be at least " + std::to_string(floor) + " on " + network);
        }
        if (k == "p2pStack") {
            const std::string p = v.get<std::string>();
            if (p != "legacy" && p != "dual" && p != "zakura")
                return fail("p2pStack must be \"legacy\", \"dual\", or \"zakura\"");
        }
        if ((k == "cacheDir" || k == "listenAddr" || k == "logFilter") && v.get<std::string>().empty())
            return fail(k + " must not be empty");
    }
    json& stored = m_config[network];
    if (!stored.is_object()) stored = json::object();
    for (auto& [k, v] : config.items()) stored[k] = v;
    persist();
    if (network == "regtest") loadRegtest();
    return {true, settingsFor(network)};
}

void ZakuradModuleImpl::persist() {
    if (m_persistDir.empty()) return;
    const fs::path path = fs::path(m_persistDir) / "zakurad.json";
    const fs::path tmp = path.string() + ".tmp";
    { std::ofstream f(tmp); f << m_config.dump(2); }
    std::error_code ec;
    fs::rename(tmp, path, ec);
}

std::string ZakuradModuleImpl::zakuradToml(const std::string& network, const json& s) const {
    const std::string cacheDir = s["cacheDir"].get<std::string>();
    const std::string indexer = s["exposeIndexer"].get<std::string>();
    const std::string rpc = s["exposeJsonRpc"].get<std::string>();
    const std::string p2pStack = s["p2pStack"].get<std::string>();
    const std::string storageMode = s["storageMode"].get<std::string>();
    const int64_t txRetention = s["txRetention"].get<int64_t>();

    std::string t = "[network]\n";
    t += "network = " + tomlString(network == "mainnet" ? "Mainnet" : network == "testnet" ? "Testnet" : "Regtest") + "\n";
    t += "listen_addr = " + tomlString(s["listenAddr"].get<std::string>()) + "\n";
    t += "cache_dir = " + tomlString(cacheDir) + "\n";
    t += "peerset_initial_target_size = " + std::to_string(s["peersetInitialTargetSize"].get<int64_t>()) + "\n";
    t += "p2p_stack = " + tomlString(p2pStack) + "\n";

    if (p2pStack != "legacy") {
        t += "\n[network.zakura]\n";
        const std::string zaddr = s["zakuraListenAddr"].get<std::string>();
        if (!zaddr.empty()) t += "listen_addr = " + tomlString(zaddr) + "\n";
        if (network == "regtest") t += "bootstrap_peers = []\n";
    }
    if (network == "regtest") {
        t += "\n[network.testnet_parameters.activation_heights]\n";
        for (const auto& [key, height] : m_regtestHeights) t += key + " = " + std::to_string(height) + "\n";
    }

    t += "\n[state]\ncache_dir = " + tomlString(cacheDir) + "\n";
    if (network == "regtest") t += "debug_skip_non_finalized_state_backup_task = true\n";
    if (storageMode == "pruned") {
        t += "storage_mode = { pruned = { tx_retention = " + std::to_string(txRetention) + " } }\n";
    } else {
        t += "storage_mode = \"archive\"\n";
    }

    if (network == "regtest" && !s["minerAddress"].get<std::string>().empty())
        t += "\n[mining]\nminer_address = " + tomlString(s["minerAddress"].get<std::string>()) + "\n";
    if (!indexer.empty() || !rpc.empty()) {
        t += "\n[rpc]\n";
        if (!rpc.empty()) t += "listen_addr = " + tomlString(rpc) + "\n";
        if (!indexer.empty()) t += "indexer_listen_addr = " + tomlString(indexer) + "\n";
        t += "enable_cookie_auth = true\ncookie_dir = " + tomlString(cacheDir) + "\n";
    }
    return t;
}

StdLogosResult ZakuradModuleImpl::start(const std::string& network) {
    if (m_unloading) return fail("unloading");
    json options;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (network == "regtest") loadRegtest();
        if (!knownNetwork(network)) return fail("unknown network: " + network);
        if (m_persistDir.empty()) return fail("no persistence path yet");
        if (network == "regtest" && !m_regtestError.empty()) return fail(m_regtestError);
        const json s = settingsFor(network);
        std::error_code ec;
        fs::create_directories(s["cacheDir"].get<std::string>(), ec);
        if (ec) return fail("cacheDir: " + ec.message());
        const bool expose = !s["exposeIndexer"].get<std::string>().empty()
                         || !s["exposeJsonRpc"].get<std::string>().empty();
        options = {{"config", zakuradToml(network, s)}, {"logFile", m_logFile},
                   {"logFilter", s["logFilter"]}, {"exposeRpc", expose}};
    }
    if (ZAKURAD_start(options.dump().c_str()) != 0) {
        const std::string why = takeString(ZAKURAD_last_error());
        refresh();
        return fail(why);
    }
    refresh();
    return {true, status()};
}

StdLogosResult ZakuradModuleImpl::stop() {
    const int st = ZAKURAD_state();
    if (st == ZAKURAD_RUNNING || st == ZAKURAD_STARTING) refresh("stopping");
    ZAKURAD_stop();
    refresh();
    return {true, status()};
}

StdLogosResult ZakuradModuleImpl::pruneState(const std::string& network, bool dryRun) {
    if (m_unloading) return fail("unloading");
    json opts;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (network == "regtest") loadRegtest();
        if (!knownNetwork(network)) return fail("unknown network: " + network);
        if (m_persistDir.empty()) return fail("no persistence path yet");
        const json s = settingsFor(network);
        opts = {
            {"config", zakuradToml(network, s)},
            {"txRetention", s["txRetention"].get<int64_t>()},
            {"dryRun", dryRun},
        };
    }
    const std::string raw = takeString(ZAKURAD_prune_state(opts.dump().c_str()));
    json res = json::parse(raw, nullptr, false);
    if (!res.is_object()) return fail("unreadable prune result: " + raw);
    if (!res.value("ok", false)) return fail(res.value("error", raw));
    refresh();
    return {true, res};
}

LogosShutdown ZakuradModuleImpl::aboutToUnload() {
    m_unloading = true;
    if (m_stopThread.joinable()) return LogosShutdown::Asynchronous;
    const int st = ZAKURAD_state();
    if (st == ZAKURAD_STOPPED || st == ZAKURAD_FAILED) {
        unloadLog("aboutToUnload: node not running");
        return LogosShutdown::Synchronous;
    }
    unloadLog("aboutToUnload: stopping node");
    m_stopThread = std::thread([this] {
        const auto t0 = std::chrono::steady_clock::now();
        ZAKURAD_stop();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        unloadLog("aboutToUnload: node stopped in " + std::to_string(ms) + " ms; "
                  + takeString(ZAKURAD_status_json()));
        unloadFinished();
    });
    return LogosShutdown::Asynchronous;
}

void ZakuradModuleImpl::unloadLog(const std::string& line) {
    std::string dir;
    { std::lock_guard<std::mutex> lock(m_mutex); dir = m_persistDir; }
    if (!dir.empty()) appendLine((fs::path(dir) / "unload.log").string(), line);
}

void ZakuradModuleImpl::pollLoop() {
    std::unique_lock<std::mutex> lock(m_pollMutex);
    while (!m_pollStop) {
        lock.unlock();
        refresh();
        lock.lock();
        m_pollWake.wait_for(lock, std::chrono::seconds(1), [this] { return m_pollStop.load(); });
    }
}

void ZakuradModuleImpl::refresh(const char* forceState) {
    std::lock_guard<std::mutex> emitLock(m_emitMutex);
    const std::string raw = takeString(ZAKURAD_status_json());
    json st = json::parse(raw, nullptr, false);
    if (!st.is_object() || !st.contains("state") || !st["state"].is_string())
        st = json{{"state", stateName(ZAKURAD_state())}, {"lastError", "unreadable status: " + raw}};
    const auto now = std::chrono::steady_clock::now();
    if (forceState) st["state"] = forceState;
    else {
        std::lock_guard<std::mutex> lock(m_sampleMutex);
        m_sample = st;
        m_sampleAt = now;
    }
    const std::string state = st.value("state", "");
    if (state == m_emittedState || m_unloading) return;
    m_emittedState = state;
    zakuradStateChanged(decorate(std::move(st), now, true).dump());
}

json ZakuradModuleImpl::decorate(json st, std::chrono::steady_clock::time_point at, bool sampled) {
    st["chainAgeSecs"] = sampled ? std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - at).count() : -1;
    const auto num = [&st](const char* k) {
        return st.contains(k) && st[k].is_number() ? st[k].get<double>() : -1.0;
    };
    const double height = num("height"), estimated = num("estimatedHeight");
    const bool regtest = st.contains("network") && st["network"] == "Regtest";
    st["syncPercent"] = height < 0 ? -1.0 : regtest ? 100.0
        : estimated > 0 ? std::min(100.0, std::floor(height * 10000.0 / estimated) / 100.0) : -1.0;
    return st;
}

LogosMap ZakuradModuleImpl::status() {
    json st;
    std::chrono::steady_clock::time_point at;
    {
        std::lock_guard<std::mutex> lock(m_sampleMutex);
        st = m_sample;
        at = m_sampleAt;
    }
    const bool sampled = st.is_object();
    if (!sampled) st = json::object();
    st["state"] = stateName(ZAKURAD_state());
    return decorate(std::move(st), at, sampled);
}

std::string ZakuradModuleImpl::grpc(const std::string& path, const std::string& bodyBase64) {
    if (m_unloading) return refusal("unloading");
    if (path.size() < 2 || path[0] != '/') return refusal("path must be a full gRPC path");
    std::vector<uint8_t> body;
    if (!base64Decode(bodyBase64, body)) return refusal("body is not base64");
    static const uint8_t kEmpty = 0;
    uint8_t* out = nullptr;
    size_t outLen = 0;
    const int status = ZAKURAD_grpc(path.c_str(), body.empty() ? &kEmpty : body.data(), body.size(), &out, &outLen);
    const std::string message = status == 0 ? "" : takeString(ZAKURAD_last_error());
    std::string encoded = out ? base64Encode(out, outLen) : "";
    if (out) ZAKURAD_free_bytes(out, outLen);
    return json{{"ok", true}, {"status", status}, {"message", message}, {"body", std::move(encoded)}}.dump();
}

std::string ZakuradModuleImpl::rpc(const std::string& method, const std::string& paramsJson) {
    if (m_unloading) return rpcRefusal(-9, "unloading");
    return takeString(ZAKURAD_rpc(method.c_str(), paramsJson.empty() ? nullptr : paramsJson.c_str()));
}

std::string ZakuradModuleImpl::logTail(int64_t lines) {
    std::string path;
    { std::lock_guard<std::mutex> lock(m_mutex); path = m_logFile; }
    if (path.empty() || lines <= 0) return "";
    lines = std::min<int64_t>(lines, 10000);
    std::ifstream f(path, std::ios::binary);
    if (!f) return "";
    f.seekg(0, std::ios::end);
    const std::streamoff size = f.tellg();
    std::string tail;
    std::streamoff pos = size;
    int64_t newlines = 0;
    while (pos > 0) {
        const std::streamoff chunk = std::min<std::streamoff>(pos, 64 * 1024);
        pos -= chunk;
        std::string buf(static_cast<size_t>(chunk), '\0');
        f.seekg(pos);
        f.read(buf.data(), chunk);
        tail.insert(0, buf);
        newlines = std::count(tail.begin(), tail.end(), '\n') - (!tail.empty() && tail.back() == '\n');
        if (newlines >= lines) break;
    }
    size_t start = 0;
    for (int64_t skip = newlines - lines; skip >= 0 && start < tail.size(); --skip)
        start = tail.find('\n', start) + 1;
    std::string out = tail.substr(start);
    if (!out.empty() && out.back() != '\n') out += '\n';
    return out;
}
