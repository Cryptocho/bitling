#pragma once

#include "client.hpp"
#include "frame.hpp"
#include "host_socket.hpp"
#include "layout_json.hpp"
#include "peer.hpp"
#include "rsp.hpp"

#include <sim/circuit.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace bitling::daemon {

struct HostSocketOptIn final {
    std::string partId;
    std::string endpoint;
};

struct WorkspaceOptions final {
    std::vector<std::string> hostUartBoards;
    std::vector<HostSocketOptIn> hostSockets;
    std::optional<HostRfPeerConfig> hostRfPeer;
    std::optional<EntangledChannelPeerConfig> hostEntangledPeer;
    bool demo = false;
    bool living = false;
    std::filesystem::path firmwareDirectory;
};

class WorkspaceLock {
public:
    explicit WorkspaceLock(std::filesystem::path directory);
    ~WorkspaceLock();

    WorkspaceLock(const WorkspaceLock&) = delete;
    WorkspaceLock& operator=(const WorkspaceLock&) = delete;

    const std::filesystem::path& directory() const noexcept;

private:
    std::filesystem::path directory_;
    int fd_ = -1;
};

class Workspace {
public:
    explicit Workspace(std::filesystem::path directory);
    ~Workspace();

    Workspace(const Workspace&) = delete;
    Workspace& operator=(const Workspace&) = delete;

    void load(WorkspaceOptions options);
    nlohmann::json dispatch(const nlohmann::json& request);
    void step(std::uint32_t quanta);
    void refreshClock();
    void save();
    void closeBridges();
    bitling::RspCallbacks rspCallbacks(std::string boardId);
    bool debugExecutionRequested() const;
    void requestShutdown() noexcept;

    std::filesystem::path directory() const;
    std::vector<std::string> hostUartPaths() const;
    std::vector<std::string> hostSocketPaths() const;
    bool shutdownRequested() const noexcept;

private:
    struct HostUart;
    struct HostSocketBridge;

    nlohmann::json dispatchLocked(const nlohmann::json& request);
    nlohmann::json boardJson(const sim::Board& board) const;
    nlohmann::json partJson(const sim::Part& part) const;
    ApplyResult applyCommandLocked(const Command& command);
    void saveLocked();
    void saveChronosLocked();
    void saveDeskLocked();
    bool refreshChronosLocked();
    void saveBoardLocked(const sim::Board& board);
    void createHostUartLocked(const sim::Part& part);
    void reconcileHostUartsLocked();
    void createHostSocketLocked(const std::string& partId,
                                const std::string& endpoint);
    void releaseHostSocketLocked(const std::string& partId);
    void reconcileHostSocketsLocked();
    void pumpHostUartsLocked();
    void pumpHostSocketsLocked();
    void pumpHostRfPeerLocked();
    void receiveHostEntangledPeerLocked();
    void pumpHostEntangledPeerLocked();
    void stepLocked(std::uint32_t quanta);
    void updateGuestPersistenceLocked();
    bool updateLedFaultsLocked();
    void restoreLedFaultsLocked();
    void updateDebugExecutionLocked();
    std::uint64_t chronoSecondsLocked(std::string_view id = {}) const;
    std::uint64_t chronoEpochSecondsLocked(std::string_view id = {}) const;
    std::optional<sim::Board> findBoardLocked(std::string_view id) const;
    std::optional<sim::Part> findPartLocked(std::string_view id) const;

    std::filesystem::path directory_;
    mutable std::mutex mutex_;
    Desk desk_;
    sim::Circuit circuit_;
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> firmwareImages_;
    std::map<std::string, std::uint32_t, std::less<>> persistedFlashDataWords_;
    std::set<std::string, std::less<>> burnedLeds_;
    std::map<std::string, std::array<bool, 3>, std::less<>>
        burnedRgbLedChannels_;
    std::set<std::string, std::less<>> debuggerRunning_;
    std::map<std::string, std::shared_ptr<HostUart>, std::less<>> hostUarts_;
    std::set<std::string, std::less<>> hostUartOptIns_;
    std::set<std::string, std::less<>> hostSocketOptIns_;
    std::map<std::string, std::string, std::less<>> hostSocketSettings_;
    std::map<std::string, std::unique_ptr<HostSocketBridge>, std::less<>>
        hostSockets_;
    std::optional<HostRfPeerConfig> hostRfPeerSettings_;
    HostRfPeer hostRfPeer_;
    std::deque<RfAirFrame> hostRfTxQueue_;
    std::optional<EntangledChannelPeerConfig> hostEntangledPeerSettings_;
    EntangledChannelPeer hostEntangledPeer_;
    std::uint64_t quanta_ = 0;
    std::uint64_t layoutRevision_ = 0;
    std::uint64_t lastCheckpointEpoch_ = 0;
    std::filesystem::path firmwareDirectory_;
    bool workspaceWasNew_ = false;
    std::atomic<bool> shutdownRequested_{false};
};

class IpcServer {
public:
    IpcServer(Workspace& workspace, std::filesystem::path socketPath);
    ~IpcServer();

    IpcServer(const IpcServer&) = delete;
    IpcServer& operator=(const IpcServer&) = delete;

    void start();
    void stop();
    std::filesystem::path socketPath() const;

private:
    void acceptLoop();
    bool serve(int fd);

    Workspace& workspace_;
    std::filesystem::path socketPath_;
    std::atomic<bool> stopping_{false};
    std::atomic<int> activeClient_{-1};
    int listenFd_ = -1;
    std::thread thread_;
};

} // namespace bitling::daemon
