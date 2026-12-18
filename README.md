# Nereid performance analysis

This repository is just some collected utilities for measuring the performance of the [Nereid inference server](https://github.com/ngpaladi/nereid-server). Targeted towards running benchmarks on HPC systems.

## Framework benchmark (`nereid-bench`)

The C++ benchmark in `framework/` sends inference requests to a Nereid server from one or more concurrent clients, as described by a YAML config, and writes a single JSON report. It can launch the server itself or connect to one that is already running, and records the server's CPU, memory and GPU usage (including any child processes it starts) when it launched the server or is given its PID.

### Building

```bash
cd framework
./build.sh -j 8
```

The first build fetches and compiles gRPC and the other dependencies, which takes a while; later builds only recompile the benchmark's own sources. The binary is `framework/build/nereid-bench`.

GPU metrics use NVML, the library `nvidia-smi` is built on, which is linked from the system rather than fetched: the build needs a CUDA toolkit (for `nvml.h`; e.g. `module load cuda` on a cluster, or set `CUDAToolkit_ROOT`), and the binary won't start without the NVIDIA driver's `libnvidia-ml.so.1`. If the library loads but NVML can't be initialized (as on a node with no GPU driver running), the benchmark still runs and the report says why GPU metrics are missing.

### Running

```bash
# connect to a server that is already running
./build/nereid-bench ../example_benchmark_config.yaml --address localhost --port 50051 -o report.json

# launch the server, and record its CPU/memory usage in the report
./build/nereid-bench ../example_benchmark_config.yaml --launch-server \
	--server-binary /full/path/to/nereid-server --server-log server.log -o report.json

# connect to a server started elsewhere, and record its CPU/memory usage via its PID
./build/nereid-bench ../example_benchmark_config.yaml --server-pid "$SERVER_PID" -o report.json
```

Usage is measured for the given process together with all of its descendants, so `--server-pid` works with a server run in a container: pass the PID of the launching command (e.g. `$!` after `apptainer run ... &`), whose idle supervisor process adds next to nothing, and the containerized server and any backend subprocesses it starts are counted under it. The PID must be the server's own process or an ancestor of it.

Run `./build/nereid-bench --help` for all options. Every option except `--server-pid` can also be set in the config file; the command line takes precedence.

The config is checked before anything is launched, and every problem found is reported at once. The program exits with status 1 if the config is invalid or any part of the benchmark fails.

### Configuration

See [`example_benchmark_config.yaml`](example_benchmark_config.yaml). A config has two parts:

- **`models`**: the models to benchmark, with their input names, dtypes and shapes (without the batch dimension). Shapes are checked against what the server reports, and are needed to fill in any dynamic dimensions.
- **`runs`**: what to run. Runs execute one after another, and run names must be unique.
  - A **run** is a list of **stages**, which also execute one after another.
  - A **stage** is a list of **client sequences**. Each sequence is one client: its own thread with its own connection to the server. All clients in a stage start together, and the stage ends once every client has finished its sequence.
  - A **sequence** is a list of **steps**, run in order. Each step sends requests to `model_name` with batch size `batch_size` until its stop condition is met:
    - `stop_condition: "NUM_TRIALS"` stops after `stop_value` requests.
    - `stop_condition: "TIME"` stops after `stop_value` seconds.
    - `stop_condition: "SIGNAL"` is reserved for future use and is currently rejected.

For multi-client scans, prefer `TIME` steps: clients running `NUM_TRIALS` steps drift apart, so they may not be running the same step at the same time. To repeat a sequence for several identical clients, use a YAML anchor (`&name`) and aliases (`*name`), as the example config does.

If any client fails, the other clients in its stage stop, and no further stages or runs are started.

### Report

The report is one JSON file (default `nereid_benchmark_summary.json`):

| Key | Contents |
|---|---|
| `status` | `"completed"` or `"failed"` |
| `start_time` | Wall-clock time that every `*_s` time in the report is measured from |
| `server` | Server address, name and version |
| `models` | Each model's resolved spec (dynamic dimensions filled in) |
| `runs` | One entry per run that was started (see below) |
| `hardware_metrics` | Server CPU utilization (% of one core) and RAM (RSS, MB), sampled every 250 ms and summed over the server process and all of its descendants, with `num_processes` counted in that tree and `elapsed_sec` on the same time base as `*_s`. Memory shared between processes in the tree (such as libraries several of them load) is counted once per process. Its `gpu` object has GPU metrics from NVML for the same samples (see below). Only present with `--launch-server` or `--server-pid`. |

`hardware_metrics.gpu` has `available` (whether NVML could be initialized; if not, `error` says why), the NVIDIA `driver_version`, and `devices`: one entry for each GPU this process can see, with its NVML `index` (as `nvidia-smi` numbers it, regardless of `CUDA_VISIBLE_DEVICES`), `name`, `uuid` and `memory_total_mb`, and these series, one value per entry of `elapsed_sec`:

- `mem_mb`: GPU memory held by the server process tree, as `nvidia-smi` reports it per process. This is the CUDA context plus everything allocated, including memory a caching allocator (such as PyTorch's) has reserved but isn't using.
- `sm_util`: percent of the interval that the tree's kernels were running on the GPU, summed over its processes. A kernel counts however few SMs it occupies, so this is an upper bound on how busy the GPU's compute was, not SM occupancy.
- `device_mem_used_mb` and `device_util`: the same for the whole GPU, including other users' processes.

The driver samples utilization every 1/6 s to 1 s depending on the GPU, and each value averages the samples it took during that interval; `sm_util` and `device_util` are `null` for an interval in which it took none. Any value is `null` if NVML couldn't be queried for that sample. Processes are matched to the tree by PID, so a server in a container with its own PID namespace won't be matched (Apptainer shares the host's by default).

Each run has a `name`, `status` and `stages`. Each stage has:

- `status`, `num_clients`, `start_time`, and `start_s`/`end_s`
- `clients`: each client's `client_id`, `status` (`completed`, `failed`, `stopped_early` when another client failed, or `not_started`) and `steps`
- `aggregate`: one entry per step index, combining that step across every client that completed it

Each step (and aggregate entry) reports:

- `model_name`, `batch_size`, `start_s`, `end_s` and `num_requests`.
- `latency_us`: request latency in microseconds, with `mean`, `std`, `stderr`, `min`, `p50`, `p90`, `p95`, `p99`, `p999` and `max`.
- `throughput_per_s`: inferences (requests × batch size) per second of the step's wall-clock duration. For an aggregate entry, it is the sum of the clients' throughputs.
- Client steps also have `stop_condition`, `stop_value`, the wall-clock `start_time` and `duration_s`.
- Aggregate entries also have `clients` (which clients contributed) and `overlap_s`, how long all of them were running that step at the same time. An overlap close to each client's duration means the aggregate throughput reflects truly concurrent load.

If the benchmark fails partway, the report is still written with everything that completed, and `status` is `"failed"`. A stage records only the steps its clients completed.
