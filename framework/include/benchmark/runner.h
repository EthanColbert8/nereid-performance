#pragma once

#include "benchmark/context.h"
#include "benchmark/desc.h"
#include "logging/logger.h"

#include <chrono>
#include <cstddef>

#include <nlohmann/json.hpp>

namespace benchmark {

    // Runs the benchmark described by the context. Each stage runs one BenchmarkThread per client
    // sequence; the stage ends once every client has finished its sequence.
    class BenchmarkRunner {
        private:
            logging::Logger* logger;
            const BenchmarkContext* ctx;
            std::chrono::steady_clock::time_point reference; // report times ("_s") are relative to this

            bool RunStage(const Run& run, size_t stage_idx, nlohmann::json& stage_json);

        public:
            // ctx must outlive the runner
            BenchmarkRunner(logging::Logger* logger, const BenchmarkContext* ctx, std::chrono::steady_clock::time_point reference);

            // Runs every stage of every run in order, appending one entry per run to runs_json (an array).
            // Stops at the first stage that doesn't complete and returns false; everything up to and
            // including that stage is still in runs_json.
            bool RunAll(nlohmann::json& runs_json);
    };

} // namespace benchmark
