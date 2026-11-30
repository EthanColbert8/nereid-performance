#pragma once

#include "benchmark/context.h"
#include "benchmark/desc.h"
#include "benchmark/threads.h"
#include "logging/logger.h"

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace benchmark {

    enum class ClientStatus {
        COMPLETED,     // ran every step of its sequence
        STOPPED_EARLY, // stopped because another client in the stage failed
        FAILED,        // this client hit an error
        NOT_STARTED,   // its thread could not be started
    };

    const char* ClientStatusToString(ClientStatus status);

    // What one client did during a stage. results is null if the client never started.
    struct ClientOutcome {
        size_t client_id = 0;
        const Sequence* sequence = nullptr;
        const std::vector<StepResult>* results = nullptr;
        ClientStatus status = ClientStatus::NOT_STARTED;
    };

    struct StageTiming {
        std::string start_time; // wall clock, same format as the logs
        std::chrono::steady_clock::time_point start;
        std::chrono::steady_clock::time_point end;
    };

    // Builds the JSON for one stage: per-client step results, plus per-step-index aggregates across
    // all clients that completed that step. Times ending in "_s" are seconds since `reference`.
    nlohmann::json BuildStageReport(
        size_t stage_idx,
        bool completed,
        const std::vector<ClientOutcome>& clients,
        const StageTiming& timing,
        std::chrono::steady_clock::time_point reference,
        logging::Logger& logger
    );

    // Server name, version and address
    nlohmann::json BuildServerReport(const BenchmarkContext& ctx);

    // The resolved spec (with dynamic dimensions filled in) of every model in the model directory
    nlohmann::json BuildModelsReport(const BenchmarkContext& ctx);

} // namespace benchmark
