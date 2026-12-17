#include "benchmark/runner.h"
#include "benchmark/context.h"
#include "benchmark/desc.h"
#include "benchmark/report.h"
#include "benchmark/threads.h"
#include "logging/logger.h"
#include "utils/timestamp.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace benchmark {

    BenchmarkRunner::BenchmarkRunner(logging::Logger* logger, const BenchmarkContext* ctx, std::chrono::steady_clock::time_point reference)
        : logger(logger), ctx(ctx), reference(reference) {}

    bool BenchmarkRunner::RunAll(nlohmann::json& runs_json) {
        if (!runs_json.is_array()) {
            runs_json = nlohmann::json::array();
        }

        for (const Run& run : ctx->runs) {
            logger->info("Starting run \"%s\" (%zu stage(s))", run.name.c_str(), run.stages.size());

            nlohmann::json run_json = nlohmann::json::object();
            run_json["name"] = run.name;
            run_json["stages"] = nlohmann::json::array();

            for (size_t stage_idx = 0; stage_idx < run.stages.size(); stage_idx++) {
                nlohmann::json stage_json;
                const bool ok = RunStage(run, stage_idx, stage_json);
                run_json["stages"].push_back(stage_json);

                if (!ok) {
                    run_json["status"] = "failed";
                    runs_json.push_back(run_json);
                    return false;
                }
            }

            run_json["status"] = "completed";
            runs_json.push_back(run_json);
        }

        return true;
    }

    bool BenchmarkRunner::RunStage(const Run& run, size_t stage_idx, nlohmann::json& stage_json) {
        const Stage& stage = run.stages[stage_idx];
        const size_t num_clients = stage.client_sequences.size();

        logger->info("Run \"%s\", stage %zu: starting %zu client(s)", run.name.c_str(), stage_idx, num_clients);

        std::atomic<bool> abort(false);
        StartGate gate(num_clients);
        std::vector<std::unique_ptr<BenchmarkThread>> threads;
        threads.reserve(num_clients);

        StageTiming timing;
        char start_time[32];
        utils::FormatTimestamp(start_time, sizeof(start_time));
        timing.start_time = start_time;
        timing.start = std::chrono::steady_clock::now();

        size_t num_started = 0;
        for (size_t client_id = 0; client_id < num_clients; client_id++) {
            threads.push_back(std::make_unique<BenchmarkThread>(client_id, ctx, &stage.client_sequences[client_id], &gate, &abort, logger));

            if (!threads.back()->Start()) {
                // The clients already started would wait at the gate forever for this one
                abort.store(true);
                gate.Release();
                break;
            }
            num_started++;
        }

        for (auto& thread : threads) {
            thread->Join();
        }
        timing.end = std::chrono::steady_clock::now();

        // Threads are joined, so their results are safe to read
        bool completed = true;
        std::vector<ClientOutcome> outcomes(num_clients);

        for (size_t client_id = 0; client_id < num_clients; client_id++) {
            ClientOutcome& outcome = outcomes[client_id];
            outcome.client_id = client_id;
            outcome.sequence = &stage.client_sequences[client_id];

            if (client_id >= num_started) {
                outcome.status = ClientStatus::NOT_STARTED;
                completed = false;
                continue;
            }

            const BenchmarkThread& thread = *threads[client_id];
            outcome.results = &thread.Results();

            if (thread.Failed()) {
                outcome.status = ClientStatus::FAILED;
                completed = false;
            }
            else if (thread.StoppedEarly()) {
                outcome.status = ClientStatus::STOPPED_EARLY;
                completed = false;
            }
            else {
                outcome.status = ClientStatus::COMPLETED;
            }
        }

        // Must happen before `threads` goes out of scope, since outcomes point into it
        stage_json = BuildStageReport(stage_idx, completed, outcomes, timing, reference, *logger);

        const double elapsed_s = std::chrono::duration<double>(timing.end - timing.start).count();
        if (completed) {
            logger->info("Run \"%s\", stage %zu: completed in %.1f s", run.name.c_str(), stage_idx, elapsed_s);
        }
        else {
            std::string failed_clients;
            for (const ClientOutcome& outcome : outcomes) {
                if (outcome.status == ClientStatus::FAILED || outcome.status == ClientStatus::NOT_STARTED) {
                    if (!failed_clients.empty()) { failed_clients += ", "; }
                    failed_clients += std::to_string(outcome.client_id);
                }
            }
            logger->error(
                "Run \"%s\", stage %zu: failed after %.1f s (failed client(s): %s); stopping the benchmark",
                run.name.c_str(), stage_idx, elapsed_s, failed_clients.c_str()
            );
        }

        return completed;
    }

} // namespace benchmark
