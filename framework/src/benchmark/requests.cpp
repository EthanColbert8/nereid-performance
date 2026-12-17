#include "benchmark/requests.h"
#include "benchmark/desc.h"
#include "analysis/stats.h"
#include "logging/logger.h"
#include "nereid/model.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <random>
#include <vector>

#include <grpcpp/grpcpp.h>
#include "grpc_service.grpc.pb.h"
#include "grpc_service.pb.h"

namespace benchmark {

    namespace {

        // Input pools: with P random tensors per input and N inputs, there are P^N distinct requests
        // (16 tensors and ParticleNet's 6 inputs give ~16.8 million). Pools are capped by a memory
        // budget so large batches or inputs don't use too much memory.
        constexpr size_t MAX_INPUT_POOL_SIZE = 16;
        constexpr size_t MIN_INPUT_POOL_SIZE = 2;
        constexpr size_t INPUT_POOL_BUDGET_BYTES = 64 * 1024 * 1024; // per client, all inputs together

        size_t InputPoolSize(size_t request_bytes) {
            if (request_bytes == 0) { return MAX_INPUT_POOL_SIZE; }

            const size_t fits_in_budget = INPUT_POOL_BUDGET_BYTES / request_bytes;
            return std::min(MAX_INPUT_POOL_SIZE, std::max(MIN_INPUT_POOL_SIZE, fits_in_budget));
        }

        bool ValidateResponse(
            const nereid::ModelSpec& spec,
            const inference::ModelInferResponse& response,
            int batch_size,
            logging::Logger* logger
        ) {
            if (response.outputs_size() != static_cast<int>(spec.outputs.size())) {
                logger->error("unexpected output count for model \"%s\": expected %zu, got %d", spec.name.c_str(), spec.outputs.size(), response.outputs_size());
                return false;
            }

            for (int i = 0; i < response.outputs_size(); i++) {
                const auto& output = response.outputs(i);
                if (output.name() != spec.outputs[i].name) {
                    logger->error(
                        "unexpected output tensor name for model \"%s\": expected \"%s\", got \"%s\"",
                        spec.name.c_str(), spec.outputs[i].name.c_str(), output.name().c_str()
                    );
                    return false;
                }

                if (output.shape_size() > 0 && output.shape(0) != batch_size) {
                    logger->error("unexpected output batch dimension for model \"%s\": expected %d, got %lld", spec.name.c_str(), batch_size, static_cast<long long>(output.shape(0)));
                    return false;
                }
            }

            return true;
        }

    } // namespace

    bool RunRequestLoop(
        inference::GRPCInferenceService::Stub* stub,
        const nereid::ModelSpec& spec,
        const Step& step,
        std::mt19937& rng,
        analysis::RunningStats& latency_stats,
        RequestLoopSummary& summary,
        logging::Logger* logger,
        const RequestLoopHook& hook
    ) {
        summary = RequestLoopSummary{};

        // Config validation should already have caught this; guard here too
        if (step.stop_condition == StopConditionType::SIGNAL) {
            logger->error("SIGNAL stop condition is not yet implemented (model \"%s\")", spec.name.c_str());
            return false;
        }
        // NOTE (Ethan): restore this check (and drop the one above) once SIGNAL is implemented
        // if (step.stop_condition == StopConditionType::SIGNAL && !hook) {
        //     logger->error("SIGNAL stop condition requires a hook to end the request loop");
        //     return false;
        // }

        if (step.stop_value <= 0 && step.stop_condition != StopConditionType::SIGNAL) {
            logger->error("invalid stop value %d for model \"%s\"", step.stop_value, spec.name.c_str());
            return false;
        }

        const int batch_size = step.batch_size;

        inference::ModelInferRequest request;
        request.set_model_name(spec.name);
        if (!spec.version.empty()) {
            request.set_model_version(spec.version);
        }

        // Number of floats in each input tensor (including the batch dimension)
        std::vector<size_t> element_counts;
        element_counts.reserve(spec.inputs.size());
        size_t request_bytes = 0;

        for (size_t i = 0; i < spec.inputs.size(); i++) {
            const nereid::TensorSpec& input_spec = spec.inputs[i];

            auto* input = request.add_inputs();
            input->set_name(input_spec.name);
            input->set_datatype(nereid::DtypeToString(input_spec.dtype));

            size_t element_count = batch_size;
            input->add_shape(batch_size);
            for (size_t j = 0; j < input_spec.shape.size(); j++) {
                input->add_shape(input_spec.shape[j]);
                element_count *= static_cast<size_t>(input_spec.shape[j]);
            }

            element_counts.push_back(element_count);
            request_bytes += element_count * sizeof(float);
        }

        for (size_t i = 0; i < spec.outputs.size(); i++) {
            auto* output = request.add_outputs();
            output->set_name(spec.outputs[i].name);
        }

        // Each input gets its own pool of random tensors, generated once here (outside the timed loop).
        // Every request picks one tensor from each pool at random.
        const size_t pool_size = InputPoolSize(request_bytes);
        std::vector<std::vector<float>> input_pools(spec.inputs.size()); // input i, tensor j starts at j * element_counts[i]
        std::normal_distribution<float> dist(0.0f, 1.0f);

        for (size_t i = 0; i < spec.inputs.size(); i++) {
            input_pools[i].resize(pool_size * element_counts[i]);
            for (float& value : input_pools[i]) { value = dist(rng); }
        }

        logger->debug(
            "model \"%s\", batch size %d: %zu random tensors per input (%.1f MB of input pools)",
            spec.name.c_str(), batch_size, pool_size, static_cast<double>(pool_size * request_bytes) / (1024.0 * 1024.0)
        );

        std::uniform_int_distribution<size_t> pick(0, pool_size - 1);
        std::vector<const float*> chosen(spec.inputs.size());

        inference::ModelInferResponse response;

        const auto loop_start = std::chrono::steady_clock::now();
        const auto deadline = loop_start + std::chrono::seconds(step.stop_value);

        summary.start = loop_start;
        summary.end = loop_start;

        // the tight loop around running inference trials
        for (int64_t trial = 0; ; trial++) {
            if (step.stop_condition == StopConditionType::NUM_TRIALS && trial >= step.stop_value) { break; }

            request.clear_raw_input_contents();

            // ClientContext is single-use for some reason...
            grpc::ClientContext infer_context;

            for (size_t i = 0; i < input_pools.size(); i++) {
                chosen[i] = input_pools[i].data() + pick(rng) * element_counts[i];
            }

            const auto start_time = std::chrono::steady_clock::now();

            // Include input preparation for RPC call in the timing
            for (size_t i = 0; i < chosen.size(); i++) {
                request.add_raw_input_contents(chosen[i], element_counts[i] * sizeof(float));
            }

            grpc::Status infer_status = stub->ModelInfer(&infer_context, request, &response);

            const auto end_time = std::chrono::steady_clock::now();

            if (!infer_status.ok()) {
                logger->error(
                    "inference failed for model \"%s\". Error code: %d, message: %s",
                    spec.name.c_str(), infer_status.error_code(), infer_status.error_message().c_str()
                );
                return false;
            }

            if (!ValidateResponse(spec, response, batch_size, logger)) { return false; }

            const int64_t latency_us = std::chrono::duration_cast<std::chrono::microseconds>(end_time - start_time).count();
            analysis::RunningStatsPush(latency_stats, latency_us);
            summary.end = end_time;
            summary.num_requests++;

            if (hook && !hook(end_time)) { break; }
            if (step.stop_condition == StopConditionType::TIME && end_time >= deadline) { break; }
        }

        return true;
    }

} // namespace benchmark
