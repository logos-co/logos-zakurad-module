#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <logos_json.h>
#include <logos_module_context.h>
#include <logos_result.h>

/// A Zcash node (Zakura) running in-process through libzakurad_c on non-colliding ports
/// so it can coexist with zebrad_module. Supports pruned or archive storage and offline pruning.
class ZakuradModuleImpl : public LogosModuleContext {
public:
    ZakuradModuleImpl();
    ~ZakuradModuleImpl();

    /// Merge `config` into the stored settings for `network` (mainnet|testnet|regtest).
    StdLogosResult configure(const std::string& network, const LogosMap& config);

    /// Stored settings for `network`, with defaults filled in.
    LogosMap getConfig(const std::string& network);

    /// Default settings for `network`; empty for a network this instance does not run.
    LogosMap defaultConfig(const std::string& network);

    /// Start the node for `network`. Returns once its thread is running.
    StdLogosResult start(const std::string& network);

    /// Stop the node and wait for it to shut down.
    StdLogosResult stop();

    /// Run offline pruning (or dry-run preview) on `network`'s state DB while stopped.
    StdLogosResult pruneState(const std::string& network, bool dryRun);

    /// Current status and cached chain/pruning telemetry. Never blocks on the node.
    LogosMap status();

    /// Call the embedded lightwalletd CompactTxStreamer service in memory (base64 gRPC frame).
    std::string grpc(const std::string& path, const std::string& bodyBase64);

    /// Call Zakura's JSON-RPC in memory.
    std::string rpc(const std::string& method, const std::string& paramsJson);

    /// Last `lines` lines of the node's log.
    std::string logTail(int64_t lines);

logos_events:
    /// Emitted on every lifecycle transition, with the shape of status().
    void zakuradStateChanged(const std::string& payloadJson);

protected:
    void onContextReady() override;
    LogosShutdown aboutToUnload() override;

private:
    bool knownNetwork(const std::string& network) const;
    nlohmann::json defaultsFor(const std::string& network) const;
    nlohmann::json networkDefaults(const std::string& network) const;
    nlohmann::json settingsFor(const std::string& network);
    std::string zakuradToml(const std::string& network, const nlohmann::json& s) const;
    void persist();
    void loadRegtest();
    void pollLoop();
    void refresh(const char* forceState = nullptr);
    nlohmann::json decorate(nlohmann::json st, std::chrono::steady_clock::time_point at, bool sampled);
    void unloadLog(const std::string& line);

    std::mutex m_mutex;
    std::string m_persistDir;
    std::string m_logFile;
    nlohmann::json m_config = nlohmann::json::object();
    bool m_regtest = false;
    std::string m_regtestError;
    std::vector<std::pair<std::string, uint32_t>> m_regtestHeights;

    std::thread m_pollThread;
    std::atomic<bool> m_pollStop{false};
    std::mutex m_pollMutex;
    std::condition_variable m_pollWake;

    std::mutex m_sampleMutex;
    nlohmann::json m_sample;
    std::chrono::steady_clock::time_point m_sampleAt{};

    std::mutex m_emitMutex;
    std::string m_emittedState;

    std::atomic<bool> m_unloading{false};
    std::thread m_stopThread;
};
