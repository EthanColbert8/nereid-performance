#include "benchmark/report.h"
#include "benchmark/context.h"
#include "benchmark/desc.h"
#include "benchmark/threads.h"
#include "analysis/stats.h"
#include "logging/logger.h"
#include "nereid/model.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace benchmark {

    namespace {

        double SecondsSince(std::chrono::steady_clock::time_point reference, std::chrono::steady_clock::time_point t) {
            return std::chrono::duration<double>(t - reference).count();
        }

        // Inferences (not requests) per second
        double Throughput(int64_t num_requests, int batch_size, double duration_s) {
            if (duration_s <= 0.0) { return 0.0; }
            return static_cast<double>(num_requests) * batch_size / duration_s;
        }

        nlohmann::json LatencyReport(const analysis::RunningStats& stats) {
            if (stats.histogram == nullptr || analysis::RunningStatsCount(stats) == 0) {
                return nullptr;
            }

            nlohmann::json latency = nlohmann::json::object();
            latency["mean"] = analysis::RunningStatsMean(stats);
            latency["std"] = analysis::RunningStatsStdDev(stats);
            latency["stderr"] = analysis::RunningStatsStdErr(stats);
            latency["min"] = analysis::RunningStatsMin(stats);
            latency["p50"] = analysis::RunningStatsPercentile(stats, 50.0);
            latency["p90"] = analysis::RunningStatsPercentile(stats, 90.0);
            latency["p95"] = analysis::RunningStatsPercentile(stats, 95.0);
            latency["p99"] = analysis::RunningStatsPercentile(stats, 99.0);
            latency["p999"] = analysis::RunningStatsPercentile(stats, 99.9);
            latency["max"] = analysis::RunningStatsMax(stats);
            return latency;
        }

        nlohmann::json StepReport(const Step& step, const StepResult& result, std::chrono::steady_clock::time_point reference) {
            const double duration_s = std::chrono::duration<double>(result.end - result.start).count();

            nlohmann::json step_json = nlohmann::json::object();
            step_json["step_idx"] = result.step_idx;
            step_json["model_name"] = step.model_name;
            step_json["batch_size"] = step.batch_size;
            step_json["stop_condition"] = StopConditionTypeToString(step.stop_condition);
            step_json["stop_value"] = step.stop_value;
            step_json["start_time"] = result.start_timestamp;
            step_json["start_s"] = SecondsSince(reference, result.start);
            step_json["end_s"] = SecondsSince(reference, result.end);
            step_json["duration_s"] = duration_s;
            step_json["num_requests"] = result.num_requests;
            step_json["throughput_per_s"] = Throughput(result.num_requests, step.batch_size, duration_s);
            step_json["latency_us"] = LatencyReport(result.latency_us);
            return step_json;
        }

        // Combines step `step_idx` of every client that completed it. Returns null if none did.
        nlohmann::json AggregateStep(
            size_t step_idx,
            const std::vector<ClientOutcome>& clients,
            std::chrono::steady_clock::time_point reference,
            logging::Logger& logger
        ) {
            analysis::RunningStats merged = {nullptr};
            if (!analysis::RunningStatsInit(merged)) {
                logger.error("failed to allocate histogram for aggregating step %zu", step_idx);
                return nullptr;
            }

            nlohmann::json client_ids = nlohmann::json::array();
            int64_t total_requests = 0;
            double throughput_sum = 0.0;
            std::chrono::steady_clock::time_point earliest_start, latest_start, earliest_end, latest_end;

            // model name and batch size are reported only if every contributing client used the same one
            std::optional<std::string> model_name;
            std::optional<int> batch_size;
            bool same_model = true;
            bool same_batch_size = true;

            for (const ClientOutcome& client : clients) {
                if (client.results == nullptr || client.results->size() <= step_idx) { continue; }

                const StepResult& result = (*client.results)[step_idx];
                const Step& step = client.sequence->steps[result.step_idx];

                if (!analysis::RunningStatsAdd(merged, result.latency_us)) {
                    logger.warning("some latency values were dropped while aggregating step %zu", step_idx);
                }

                if (client_ids.empty()) {
                    earliest_start = latest_start = result.start;
                    earliest_end = latest_end = result.end;
                    model_name = step.model_name;
                    batch_size = step.batch_size;
                }
                else {
                    earliest_start = std::min(earliest_start, result.start);
                    latest_start = std::max(latest_start, result.start);
                    earliest_end = std::min(earliest_end, result.end);
                    latest_end = std::max(latest_end, result.end);
                    same_model = same_model && (*model_name == step.model_name);
                    same_batch_size = same_batch_size && (*batch_size == step.batch_size);
                }

                client_ids.push_back(client.client_id);
                total_requests += result.num_requests;
                throughput_sum += Throughput(result.num_requests, step.batch_size, std::chrono::duration<double>(result.end - result.start).count());
            }

            if (client_ids.empty()) {
                analysis::RunningStatsDestroy(merged);
                return nullptr;
            }

            nlohmann::json agg = nlohmann::json::object();
            agg["step_idx"] = step_idx;
            agg["clients"] = client_ids;
            agg["num_clients"] = client_ids.size();
            agg["model_name"] = same_model ? nlohmann::json(*model_name) : nlohmann::json(nullptr);
            agg["batch_size"] = same_batch_size ? nlohmann::json(*batch_size) : nlohmann::json(nullptr);
            agg["start_s"] = SecondsSince(reference, earliest_start);
            agg["end_s"] = SecondsSince(reference, latest_end);
            // how long every contributing client was running this step at the same time
            agg["overlap_s"] = std::max(0.0, std::chrono::duration<double>(earliest_end - latest_start).count());
            agg["num_requests"] = total_requests;
            agg["throughput_per_s"] = throughput_sum;
            agg["latency_us"] = LatencyReport(merged);

            analysis::RunningStatsDestroy(merged);
            return agg;
        }

        nlohmann::json TensorReport(const nereid::TensorSpec& tensor) {
            nlohmann::json tensor_json = nlohmann::json::object();
            tensor_json["name"] = tensor.name;
            tensor_json["dtype"] = nereid::DtypeToString(tensor.dtype);
            tensor_json["shape"] = tensor.shape;
            return tensor_json;
        }

    } // namespace

    const char* ClientStatusToString(ClientStatus status) {
        switch (status) {
            case ClientStatus::COMPLETED: return "completed";
            case ClientStatus::STOPPED_EARLY: return "stopped_early";
            case ClientStatus::FAILED: return "failed";
            case ClientStatus::NOT_STARTED: return "not_started";
        }
        return "unknown";
    }

    nlohmann::json BuildStageReport(
        size_t stage_idx,
        bool completed,
        const std::vector<ClientOutcome>& clients,
        const StageTiming& timing,
        std::chrono::steady_clock::time_point reference,
        logging::Logger& logger
    ) {
        nlohmann::json stage_json = nlohmann::json::object();
        stage_json["stage_idx"] = stage_idx;
        stage_json["status"] = completed ? "completed" : "failed";
        stage_json["num_clients"] = clients.size();
        stage_json["start_time"] = timing.start_time;
        stage_json["start_s"] = SecondsSince(reference, timing.start);
        stage_json["end_s"] = SecondsSince(reference, timing.end);

        nlohmann::json clients_json = nlohmann::json::array();
        size_t max_steps = 0;

        for (const ClientOutcome& client : clients) {
            nlohmann::json client_json = nlohmann::json::object();
            client_json["client_id"] = client.client_id;
            client_json["status"] = ClientStatusToString(client.status);

            nlohmann::json steps_json = nlohmann::json::array();
            if (client.results != nullptr) {
                for (const StepResult& result : *client.results) {
                    steps_json.push_back(StepReport(client.sequence->steps[result.step_idx], result, reference));
                }
                max_steps = std::max(max_steps, client.results->size());
            }
            client_json["steps"] = steps_json;

            clients_json.push_back(client_json);
        }
        stage_json["clients"] = clients_json;

        nlohmann::json aggregate_json = nlohmann::json::array();
        for (size_t step_idx = 0; step_idx < max_steps; step_idx++) {
            nlohmann::json agg = AggregateStep(step_idx, clients, reference, logger);
            if (!agg.is_null()) {
                aggregate_json.push_back(agg);
            }
        }
        stage_json["aggregate"] = aggregate_json;

        return stage_json;
    }

    nlohmann::json BuildServerReport(const BenchmarkContext& ctx) {
        nlohmann::json server = nlohmann::json::object();
        server["address"] = ctx.server_address;
        server["name"] = ctx.server_name;
        server["version"] = ctx.server_version;
        return server;
    }

    nlohmann::json BuildModelsReport(const BenchmarkContext& ctx) {
        nlohmann::json models = nlohmann::json::object();

        for (const auto& [name, spec] : ctx.model_directory) {
            nlohmann::json model = nlohmann::json::object();
            model["version"] = spec.version;
            model["platform"] = spec.platform;

            nlohmann::json inputs = nlohmann::json::array();
            for (const auto& input : spec.inputs) { inputs.push_back(TensorReport(input)); }
            model["inputs"] = inputs;

            nlohmann::json outputs = nlohmann::json::array();
            for (const auto& output : spec.outputs) { outputs.push_back(TensorReport(output)); }
            model["outputs"] = outputs;

            models[name] = model;
        }

        return models;
    }

} // namespace benchmark
