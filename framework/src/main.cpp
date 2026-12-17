#include "config/settings.h"
#include "logging/logger.h"
#include "process/control.h"
#include "process/hardware.h"
#include "nereid/service.h"
#include "benchmark/context.h"
#include "benchmark/runner.h"
#include "benchmark/validate.h"
#include "benchmark/report.h"
#include "utils/timestamp.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <signal.h>
#include <sys/types.h>

#include <nlohmann/json.hpp>

constexpr int STARTUP_TIMEOUT_SECONDS = 120;
constexpr size_t LOG_BUFFER_SIZE_BYTES = 8192;

bool WriteReport(const char* path, const nlohmann::json& report, logging::Logger& logger) {
    FILE* file = std::fopen(path, "w");
    if (file == nullptr) {
        logger.error("failed to open output file: %s", path);
        return false;
    }

    const std::string serialized = report.dump(4);
    const size_t written = std::fwrite(serialized.data(), 1, serialized.size(), file);
    std::fclose(file);

    if (written != serialized.size()) {
        logger.error("failed to write output file: %s", path);
        return false;
    }

    return true;
}

int main(int argc, char* argv[]) {
    config::Settings settings;
    config::LoadProgramSettings(settings, argc, argv);

    logging::Logger logger(settings.log_file, settings.verbose ? logging::LogLevel::DEBUG : logging::LogLevel::INFO, LOG_BUFFER_SIZE_BYTES);

    // Catch config problems before launching or waiting for a server
    if (!benchmark::ValidateRunDefinitions(settings.runs, logger)) {
        logger.error("invalid benchmark run configuration, exiting");
        return EXIT_FAILURE;
    }

    benchmark::BenchmarkContext ctx;
    nlohmann::json report = nlohmann::json::object();

    // All the stuff needed for hardware metrics collection
    process::HardwareMetricsContext hardware_metrics_context;
    process::HardwareMetrics hardware_metrics;
    std::atomic_bool stop_hardware_metrics(false);
    std::thread hardware_metrics_thread;
    bool hardware_metrics_running = false;

    process::ServerProcess server;
    server.pid = -1;
    server.owned = false;
    server.running = false;

    // Process whose CPU/RAM use (with that of its descendants) is recorded: the launched server, or the
    // one given by --server-pid. Not monitored if neither.
    pid_t monitored_pid = -1;

    if (settings.launch_server) {
        if (settings.server_pid > 0) {
            logger.warning("--server-pid (%d) is ignored with --launch-server; the launched server is monitored instead", settings.server_pid);
        }

        logger.info("Launching server binary \"%s\"", settings.server_binary_path.c_str());
        if (!process::LaunchServer(settings.server_binary_path.c_str(), server, settings.server_log_path.c_str(), logger)) {
            return EXIT_FAILURE;
        }
        if (!nereid::WaitForServerReady(settings.server_address.c_str(), settings.server_port, server.pid, STARTUP_TIMEOUT_SECONDS, logger)) {
            process::StopServer(server, logger);
            return EXIT_FAILURE;
        }
        monitored_pid = server.pid;
    }
    else {
        // Checked before waiting for the server so a wrong PID fails fast. Another user's process exists
        // but gives EPERM; its /proc stat files are still readable.
        if (settings.server_pid > 0) {
            if (kill(settings.server_pid, 0) != 0 && errno == ESRCH) {
                logger.error("no process with the server PID given (%d)", settings.server_pid);
                return EXIT_FAILURE;
            }
            monitored_pid = settings.server_pid;
        }

        if (!nereid::WaitForServerReady(settings.server_address.c_str(), settings.server_port, STARTUP_TIMEOUT_SECONDS, logger)) {
            process::StopServer(server, logger);
            return EXIT_FAILURE;
        }
    }
    logger.info("Server found ready at address \"%s:%d\"", settings.server_address.c_str(), settings.server_port);

    if (!benchmark::BuildBenchmarkContext(settings, ctx, logger)) {
        process::StopServer(server, logger);
        return EXIT_FAILURE;
    }

    if (!benchmark::ValidateRunModels(ctx, logger)) {
        process::StopServer(server, logger);
        return EXIT_FAILURE;
    }

    // Every time in the report ("_s" fields, and the hardware metrics' elapsed_sec) is relative to this
    const auto reference_time = std::chrono::steady_clock::now();
    const auto reference_wall_time = std::chrono::system_clock::now();

    char reference_timestamp[32];
    utils::FormatTimestamp(reference_timestamp, sizeof(reference_timestamp), reference_wall_time);

    // Collect hardware metrics for server process
    if (monitored_pid > 0) {
        hardware_metrics_context.interval = std::chrono::milliseconds(250); // TODO (Ethan): make this configurable
        hardware_metrics_context.server_pid = monitored_pid;
        hardware_metrics_context.start = reference_time;
        hardware_metrics_context.wall_start = reference_wall_time;

        logger.info("Collecting hardware metrics for server process (PID %d) and its child processes", monitored_pid);

        hardware_metrics_thread = std::thread(
            process::ScrapeHardwareMetrics,
            std::ref(stop_hardware_metrics),
            hardware_metrics_context,
            std::ref(hardware_metrics)
        );
        hardware_metrics_running = true;
    }

    report["start_time"] = std::string(reference_timestamp);
    report["server"] = benchmark::BuildServerReport(ctx);
    report["models"] = benchmark::BuildModelsReport(ctx);
    report["runs"] = nlohmann::json::array();

    benchmark::BenchmarkRunner runner(&logger, &ctx, reference_time);

    logger.info("Beginning benchmark");
    const bool benchmark_ok = runner.RunAll(report["runs"]);
    report["status"] = benchmark_ok ? "completed" : "failed";

    // Always stop the metrics thread and write the report, so a failure late in a long benchmark
    // doesn't throw away the stages that did complete
    if (hardware_metrics_running) {
        stop_hardware_metrics.store(true);
        hardware_metrics_thread.join();
        hardware_metrics_running = false;

        report["hardware_metrics"] = process::GenerateHardwareMetricsReport(hardware_metrics, logger);
    }

    const bool report_ok = WriteReport(settings.output_path.c_str(), report, logger);
    if (report_ok) {
        if (benchmark_ok) {
            logger.info("Benchmark finished. Report written to \"%s\"", settings.output_path.c_str());
        }
        else {
            logger.error("Benchmark failed. Partial report written to \"%s\"", settings.output_path.c_str());
        }
    }

    process::StopServer(server, logger);
    return (benchmark_ok && report_ok) ? EXIT_SUCCESS : EXIT_FAILURE;
}
