#pragma once
#include "libera/core/Expected.hpp"
#include "libera/core/LaserController.hpp"
#include "libera/net/NetConfig.hpp"
#include "libera/net/TcpClient.hpp"
#include "libera/etherdream/EtherDreamConfig.hpp"
#include "libera/etherdream/EtherDreamCommand.hpp"
#include "libera/etherdream/EtherDreamResponse.hpp"
#include "libera/etherdream/EtherDreamControllerInfo.hpp"
#include <array>
#include <cstddef>
#include <memory>
#include <string_view>
#include <string>
#include <optional>
#include <chrono>
#include <cstdint>
#include <limits>

namespace libera::etherdream {

using libera::expected;
namespace ip = libera::net::asio::ip;

#ifdef LIBERA_ENABLE_TEST_HOOKS
class EtherDreamControllerTestAccess;
#endif

/**
 * @brief Streaming controller that talks to an EtherDream DAC.
 *
 * The controller inherits the worker thread lifecycle and point buffering from
 * `LaserControllerStreaming`. Streaming-specific timing (minimum refill sizes, sleep
 * cadence, etc.) is handled entirely within this class.
 *
 * Responsibilities:
 * - Maintain the TCP connection to the DAC.
 * - Poll status frames, decode them via `EtherDreamResponse`, and react.
 * - Request points from the user callback and stream controller-formatted frames.
 * - Drive the worker loop supplied by the base class.
 */
class EtherDreamController : public libera::core::LaserController {
public:
    EtherDreamController();
    explicit EtherDreamController(EtherDreamControllerInfo info);
    ~EtherDreamController();

    // non-copyable / non-movable
    EtherDreamController(const EtherDreamController&) = delete;
    EtherDreamController& operator=(const EtherDreamController&) = delete;
    EtherDreamController(EtherDreamController&&) = delete;
    EtherDreamController& operator=(EtherDreamController&&) = delete;

    struct Ack {
        EtherDreamStatus status{};
        char command = 0;
    };


    expected<void> connect();
    expected<void> connect(const EtherDreamControllerInfo& info);

    void close();                        // idempotent
    bool isConnected() const;           // const-safe
    /// Expose last network error (if any) for higher-level status reporting.
    std::optional<std::error_code> networkError() const { return lastNetworkError(); }
    /// Returns true when the TCP link is up and no network failure is recorded.
    bool hasActiveConnection() const;
    std::optional<core::BufferState> getBufferState() const override;
    void setPointRate(std::uint32_t pointRateValue) override;
    std::string firmwareVersion() const;
    std::string hardwareVersion() const;

    
protected:
    void run() override;

private:
#ifdef LIBERA_ENABLE_TEST_HOOKS
    friend class EtherDreamControllerTestAccess;
#endif

    enum class PlaybackAction {
        None,
        Stop,
        Clear,
        Prepare,
        Begin
    };

    enum class CommandFailureKind {
        Shutdown,
        RecoverInPlace,
        NetworkFailure,
        ProtocolFailure
    };

    struct CommandResult {
        std::optional<Ack> ack{};
        CommandFailureKind failureKind = CommandFailureKind::NetworkFailure;
        std::error_code errorCode{};

        static CommandResult success(Ack value) {
            CommandResult result;
            result.ack = value;
            return result;
        }

        static CommandResult failure(CommandFailureKind kind, std::error_code ec) {
            CommandResult result;
            result.failureKind = kind;
            result.errorCode = ec;
            return result;
        }

        explicit operator bool() const { return ack.has_value(); }
        const Ack& operator*() const { return *ack; }
        const Ack* operator->() const { return &(*ack); }
        std::error_code error() const { return errorCode; }
    };

    struct ResponseFrame {
        EtherDreamResponse response{};
        std::array<std::uint8_t, 22> raw{};
        std::size_t rawSize = 0;
    };

    /// If the desired point rate changes while playback is running, restart the
    /// stream so the new rate is carried by a fresh begin command. Initial and
    /// reconnect rate selection is also carried by begin.
    void syncPointRate();


    /// Wait for the response frame to a specific command.
    CommandResult
    waitForResponse(char command,
                    bool allowWhileStopping = false,
                    std::uint64_t sequence = 0);

    /// Send the prepared command stored in commandBuffer and wait for its ACK.
    CommandResult sendCommand(bool allowWhileStopping = false);

    /// Issue the point-rate command ('q') and return the associated ACK.
    CommandResult
    sendPointRate(std::uint32_t rate);

    std::size_t targetBufferDeficitPoints();
    void sleepUntilNextPoints();

    void handleNetworkFailure(std::string_view where,
                              const std::error_code& ec);
    static bool shouldCloseConnectionAfterCommandFailure(
        const CommandResult& result);
    static CommandFailureKind commandFailureKindForResponseReadError(
        const std::error_code& ec);

    void resetPoints();
    void resetProtocolStateForConnection();
    expected<ResponseFrame> readResponseFrame(char command,
                                              std::uint64_t sequence);
    CommandResult handleResponseFrame(char command,
                                      std::uint64_t sequence,
                                      const ResponseFrame& frame);
    CommandResult handleStopConditionResponse(char command,
                                              std::uint64_t sequence,
                                              const ResponseFrame& frame);
    CommandResult handleInvalidCommandResponse(char command,
                                               std::uint64_t sequence,
                                               const ResponseFrame& frame);
    CommandResult handleBufferFullResponse(char command,
                                           std::uint64_t sequence,
                                           const ResponseFrame& frame);
    CommandResult handleUnexpectedResponse(char command,
                                           std::uint64_t sequence,
                                           const ResponseFrame& frame);
    void recordProtocolTx(std::uint64_t sequence, char opcode);
    void logProtocolRx(std::uint64_t sequence,
                       char expectedCommand,
                       const EtherDreamResponse& response,
                       const std::uint8_t* raw,
                       std::size_t rawSize) const;
    std::string describeProtocolTx(std::uint64_t sequence) const;

    int estimateBufferFullness() const;
    int targetBufferPoints() const;
    int beginBufferThresholdPoints() const;
    std::size_t maxDataCommandPoints() const;
    int usableBufferFreeSpace(int bufferFullness) const;
    bool dataPacketWouldOverflowBuffer(const EtherDreamStatus& status,
                                       std::uint64_t sequence) const;
    std::uint32_t maxSafePointRate() const;
    bool statusPointRateIsImplausible(const EtherDreamStatus& status) const;
    bool usesDmaBufferUnderrunThreshold() const;
    std::size_t playingUnderrunBufferThreshold() const;
    bool bufferIsBelowPlayingUnderrunThreshold(int bufferFullness) const;
    bool statusReportsPlayingBufferUnderrun(const EtherDreamStatus& status) const;
    PlaybackAction actionForStatus(const EtherDreamStatus& status) const;
    bool statusAllowsPointRateRecovery(const EtherDreamStatus& status) const;

    void scheduleClearRecovery(const char* recoveryReason,
                               const EtherDreamStatus& status,
                               std::uint64_t sequence = 0);
    void updatePlaybackRequirements(const EtherDreamStatus& status,
                                    std::uint64_t sequence = 0);
    void applyFreshConnectionStatus(const EtherDreamStatus& status);
    core::PointFillRequest getFillRequest();
    bool shouldRequestPoints(const core::PointFillRequest& request) const;
    bool canSendData() const;
    void sendPoints();
    void sendStop(bool allowWhileStopping = false);
    void sendClear();
    void sendPrepare();
    void sendBegin();
    CommandResult sendPing();
    void pollStatus();
    void sendOrderlyStopBeforeClose();
    void captureStreamHealthRequest(const core::PointFillRequest& request,
                                    bool requestRan,
                                    std::chrono::steady_clock::duration requestDuration);
    void recordStreamHealthRequestMiss();
    void recordStreamHealthPacket(const EtherDreamStatus& ackStatus,
                                  std::chrono::steady_clock::duration sendDuration);
    void maybeLogStreamHealthSummary(std::chrono::steady_clock::time_point now);
    void resetStreamHealth();
    void recordComputerPerformanceUnderrun();
    void recordBufferOverrun();
    void applyUnderrunRecoveryBlankToCurrentPacket();

    bool ensureConnected();
    void recordConnectFailure(const std::error_code& error, std::chrono::steady_clock::time_point now);
    bool performHandshake();
    bool shouldProbeFirmwareVersion() const;
    expected<std::string> readFirmwareVersionString();
    bool probeFirmwareVersionOnExistingConnection();

    int getBufferSize() const;

    std::optional<std::error_code> lastNetworkError() const;
    void clearNetworkError();
    EtherDreamCommand commandBuffer;

    struct ProtocolTxSnapshot {
        bool valid = false;
        std::chrono::steady_clock::time_point timestamp{};
        std::uint64_t sequence = 0;
        char opcode = 0;
        std::size_t bytes = 0;
        std::uint16_t pointCount = 0;
        std::uint16_t firstControl = 0;
        bool rateChangeBit = false;
        std::uint16_t beginFlags = 0;
        std::uint32_t commandRate = 0;
        std::size_t pendingRateChangeCount = 0;
        std::uint32_t localRate = 0;
        std::uint32_t lastSentRate = 0;
        EtherDreamStatus status{};
        std::string hex;
    };

    static constexpr std::size_t PROTOCOL_TX_HISTORY_SIZE = 8;
    const ProtocolTxSnapshot* findProtocolTxSnapshot(std::uint64_t sequence) const;

    static constexpr std::size_t STREAM_HEALTH_SAMPLE_CAPACITY = 256;
    struct StreamHealthSamples {
        std::array<double, STREAM_HEALTH_SAMPLE_CAPACITY> values{};
        std::size_t count = 0;
        std::size_t next = 0;

        void reset();
        void add(double value);
        double percentile(double fraction) const;
        double max() const;
    };

    struct PendingStreamHealthRequest {
        bool valid = false;
        bool requestRan = false;
        bool playbackWasPlaying = false;
        bool computerPerformanceUnderrun = false;
        bool recoveryBlankApplied = false;
        int estimatedBufferBeforeRequest = 0;
        int targetBufferPointCount = 0;
        int freeSpace = 0;
        core::PointFillRequest request{};
        core::PointRequestMetrics metrics{};
        std::chrono::steady_clock::duration requestDuration{};
        std::chrono::steady_clock::time_point requestCompletedAt{};
    };

    struct StreamHealthWindow {
        std::chrono::steady_clock::time_point startedAt{};
        std::uint64_t packetCount = 0;
        std::uint64_t lowBufferEvents = 0;
        std::uint64_t starvationEvents = 0;
        std::uint64_t requestMisses = 0;
        std::uint64_t paddedEvents = 0;
        std::uint64_t paddedPoints = 0;
        std::uint64_t clampedEvents = 0;
        std::uint64_t clampedPoints = 0;
        int minEstimatedBuffer = std::numeric_limits<int>::max();
        int minAckBuffer = std::numeric_limits<int>::max();
        int lastTargetBufferPoints = 0;
        StreamHealthSamples requestSamplesMs{};
        StreamHealthSamples sendSamplesMs{};
        StreamHealthSamples dataGapSamplesMs{};
    };

    EtherDreamStatus lastKnownStatus{};
    std::chrono::steady_clock::time_point lastReceiveTime{};
    libera::net::TcpClient tcpClient;
    std::optional<EtherDreamControllerInfo> controllerInfo;

    PlaybackAction playbackAction = PlaybackAction::None;
    bool connectionActive = false;
    bool clearOnFreshConnection = false;
    bool implausiblePointRateRecoveryPending = false;
    bool rebootRequiredLatched = false;

    std::optional<std::error_code> lastError;
    std::uint64_t consecutiveConnectFailures = 0;
    std::chrono::steady_clock::time_point lastConnectFailureLog{};

    size_t pendingRateChangeCount = 0;

    // Tracks the rate we've successfully told the DAC about. Only touched from
    // the worker thread, so it doesn't need to be atomic. Reset to 0 on each
    // connection because the DAC's own state is unknown.
    std::uint32_t lastSentPointRate = 0;
    std::uint64_t connectionGeneration = 0;
    std::uint64_t nextCommandSequence = 0;
    bool firmwareProbeDisabledForSession = false;
    std::array<ProtocolTxSnapshot, PROTOCOL_TX_HISTORY_SIZE> protocolTxHistory{};
    std::size_t nextProtocolTxHistoryIndex = 0;
    PendingStreamHealthRequest pendingStreamHealthRequest{};
    StreamHealthWindow streamHealthWindow{};
    std::chrono::steady_clock::time_point lastStreamHealthDataAckTime{};
    std::chrono::steady_clock::time_point lastStreamHealthWarningTime{};

    bool pendingStreamHealthRequestLikelyStarvedDac() const;

    mutable std::atomic<int> lastEstimatedBufferFullness{0};
    mutable std::atomic<int> lastKnownBufferCapacity{0};
    mutable std::mutex firmwareMutex;
    std::string firmwareVersionString;
};

} // namespace libera::etherdream
