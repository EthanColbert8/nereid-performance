import os
import logging
import argparse
import json
from matplotlib import pyplot as plt
from matplotlib.lines import Line2D
from matplotlib.ticker import FixedLocator, NullLocator, ScalarFormatter
import mplhep as hep

plt.style.use(hep.style.CMS)

# Fixed color/marker order, assigned by stage index (never cycled)
COLORS = ["#5790fc", "#f89c20", "#e42536", "#964a8b", "#9c9ca1", "#7a21dd"]
MARKERS = ["o", "s", "^", "D", "v", "P"]

def read_report(report_path):
    with open(report_path, "r") as f:
        return json.load(f)

def stage_label(stage):
    n = stage["num_clients"]
    return f"{n} client" if n == 1 else f"{n} clients"

def extract_stage_series(stage, latency_key):
    """
    Pull per-batch-size aggregate numbers out of one stage of the report.

    Returns a dict of lists sorted by batch size. Steps whose aggregate is missing,
    whose clients disagreed on batch size (batch_size is null), or which have no
    latency data are skipped with a warning.
    """
    points = []
    for agg in stage["aggregate"]:
        if agg is None:
            logging.warning(f"Stage {stage['stage_idx']}: a step has no aggregate (no client completed it). Skipping.")
            continue
        if agg["batch_size"] is None:
            logging.warning(f"Stage {stage['stage_idx']}, step {agg['step_idx']}: clients used different batch sizes. Skipping.")
            continue
        if agg["num_clients"] != stage["num_clients"]:
            logging.warning(
                f"Stage {stage['stage_idx']}, step {agg['step_idx']}: only {agg['num_clients']} of "
                f"{stage['num_clients']} clients contributed, so aggregate throughput is not comparable."
            )

        latency = None
        if agg["latency_us"] is not None:
            latency = agg["latency_us"][latency_key] / 1000.0 # us -> ms
        points.append((agg["batch_size"], agg["throughput_per_s"], latency))

    points.sort(key=lambda p: p[0])

    return {
        "batch_size": [p[0] for p in points],
        "throughput": [p[1] for p in points],
        "latency": [p[2] for p in points],
    }

def find_reference_stage(stages, reference_idx=None):
    if reference_idx is not None:
        for i, stage in enumerate(stages):
            if stage["stage_idx"] == reference_idx:
                return i
        raise ValueError(f"No stage with index {reference_idx} in run.")

    for i, stage in enumerate(stages):
        if stage["num_clients"] == 1:
            return i

    logging.warning("No single-client stage found. Using the first stage as the ratio reference.")
    return 0

def ratio_to_reference(series, reference, quantity):
    ref_by_bs = {bs: v for bs, v in zip(reference["batch_size"], reference[quantity]) if v is not None and v > 0}

    x, ratio = [], []
    for bs, v in zip(series["batch_size"], series[quantity]):
        if v is None or bs not in ref_by_bs:
            continue
        x.append(bs)
        ratio.append(v / ref_by_bs[bs])

    return x, ratio

def set_batch_size_axis(ax, batch_sizes):
    ax.set_xscale("log", base=2)
    ax.xaxis.set_major_locator(FixedLocator(batch_sizes))
    ax.xaxis.set_minor_locator(NullLocator())
    ax.xaxis.set_major_formatter(ScalarFormatter())
    ax.set_xlim(min(batch_sizes) / 1.25, max(batch_sizes) * 1.25)

def draw_ratio_plot(stage_series, reference_idx, quantity, ylabel, save_path, title=None, logy=False):
    """
    Main panel: `quantity` vs. batch size, one line per stage.
    Lower panel: ratio of each stage to the reference stage at matching batch sizes.
    """
    fig, (ax, rax) = plt.subplots(
        2, 1, sharex=True, dpi=100,
        gridspec_kw={"height_ratios": [3, 1], "hspace": 0.05},
    )

    all_batch_sizes = set()
    reference = stage_series[reference_idx][1]

    for i, (label, series) in enumerate(stage_series):
        color = COLORS[i % len(COLORS)]
        marker = MARKERS[i % len(MARKERS)]

        x = [bs for bs, v in zip(series["batch_size"], series[quantity]) if v is not None]
        y = [v for v in series[quantity] if v is not None]
        all_batch_sizes.update(x)

        ax.plot(x, y, marker=marker, linestyle="-", linewidth=2, markersize=8, color=color, label=label)

        if i != reference_idx:
            rx, ry = ratio_to_reference(series, reference, quantity)
            rax.plot(rx, ry, marker=marker, linestyle="-", linewidth=2, markersize=8, color=color)

    rax.axhline(1.0, color="#9c9ca1", linestyle="--", linewidth=1.5)

    if logy:
        ax.set_yscale("log")
    else:
        ax.set_ylim(bottom=0)
    ax.set_ylabel(ylabel)
    ax.legend()

    rax.set_ylim(bottom=0)
    rax.set_ylabel(f"Ratio to\n{stage_series[reference_idx][0]}", fontsize="small")
    rax.set_xlabel("Batch size")

    if all_batch_sizes:
        set_batch_size_axis(rax, sorted(all_batch_sizes))

    if title is not None:
        ax.set_title(title)

    plt.savefig(save_path, dpi="figure", bbox_inches="tight")
    plt.close()
    logging.info(f"Saved {save_path}")

def draw_stage_lines(ax, runs, show_steps, label_stages=True):
    """Mark stage boundaries (dashed, optionally labeled) and step boundaries (dotted) on ax."""
    # Times in the report share their origin with hardware_metrics.elapsed_sec
    for run in runs:
        for stage in run["stages"]:
            ax.axvline(stage["start_s"], color="#555555", linestyle="--", linewidth=1.5, alpha=0.8)
            if label_stages:
                ax.text(
                    stage["start_s"], 0.985, f" {stage_label(stage)}",
                    transform=ax.get_xaxis_transform(), ha="left", va="top", fontsize="x-small", color="#333333",
                )

            if show_steps:
                for agg in stage["aggregate"]:
                    if agg is None or agg["start_s"] - stage["start_s"] < 0.5:
                        continue # skip missing steps, and the first step (it coincides with the stage line)
                    ax.axvline(agg["start_s"], color="#9c9ca1", linestyle=":", linewidth=1, alpha=0.6)

def boundary_legend_handles(show_steps):
    handles = [Line2D([], [], color="#555555", linestyle="--", linewidth=1.5, label="Stage start")]
    if show_steps:
        handles.append(Line2D([], [], color="#9c9ca1", linestyle=":", linewidth=1, label="Batch size change"))
    return handles

def finite_max(values):
    finite = [v for v in values if v is not None and v == v] # v == v is False for NaN
    return max(finite) if finite else None

def gpus_used_by_server(hardware_metrics):
    """
    The GPU entries from hardware_metrics.gpu.devices on which the server held memory at some point.
    NVML lists every GPU this process could see, which on a shared node can include ones the server never touched.
    """
    gpu = hardware_metrics.get("gpu")
    if not gpu or not gpu.get("available"):
        if gpu and gpu.get("error"):
            logging.warning(f"No GPU metrics in report: {gpu['error']}")
        return []

    used = []
    for device in gpu.get("devices", []):
        peak = finite_max(device["mem_mb"])
        if peak is not None and peak > 0:
            used.append(device)
        else:
            logging.info(f"GPU {device['index']} ({device['name']}) was not used by the server. Not plotting it.")
    return used

def as_float(values):
    """Report values with nulls (no sample) as NaN, which matplotlib leaves as gaps."""
    return [float("nan") if v is None else v for v in values]

def draw_resource_plot(hardware_metrics, runs, save_path, title=None, show_steps=True):
    """
    CPU utilization (left axis) and RAM (right axis) vs. elapsed time, with stage
    boundaries (dashed, labeled) and step boundaries (dotted) marked.
    """
    time = hardware_metrics["elapsed_sec"]
    cpu = hardware_metrics["cpu_util"]
    ram = hardware_metrics["ram_mb"]

    fig, ax = plt.subplots(dpi=100, figsize=(14, 8))
    rax = ax.twinx()

    ax.plot(time, cpu, color=COLORS[0], linewidth=2)
    rax.plot(time, ram, color=COLORS[1], linewidth=2)

    ax.set_xlabel("Elapsed time (s)")
    ax.set_ylabel("Server CPU (% of one core)")
    rax.set_ylabel("Server RAM (MB)")

    ax.set_xlim(left=0, right=max(time) if time else None)
    ax.set_ylim(bottom=0, top=max(cpu) * 1.15 if cpu else None)
    rax.set_ylim(bottom=0, top=max(ram) * 1.15 if ram else None)

    draw_stage_lines(ax, runs, show_steps)

    handles = [
        Line2D([], [], color=COLORS[0], linewidth=2, label="CPU (left axis)"),
        Line2D([], [], color=COLORS[1], linewidth=2, label="RAM (right axis)"),
    ] + boundary_legend_handles(show_steps)
    ax.legend(handles=handles, loc="upper center", bbox_to_anchor=(0.5, -0.12), ncol=len(handles), fontsize="small", frameon=False)

    if title is not None:
        ax.set_title(title)

    plt.savefig(save_path, dpi="figure", bbox_inches="tight")
    plt.close()
    logging.info(f"Saved {save_path}")

def draw_resource_plot_with_gpus(hardware_metrics, gpus, runs, save_path, title=None, show_steps=True):
    """
    Upper panel: server CPU utilization and each GPU's SM utilization by the server.
    Lower panel: server RAM (RSS) and each GPU's memory held by the server, with each GPU's capacity.
    Both vs. elapsed time, with stage and step boundaries marked. The host and each GPU keep one
    color across both panels.
    """
    time = hardware_metrics["elapsed_sec"]

    fig, (util_ax, mem_ax) = plt.subplots(
        2, 1, sharex=True, dpi=100, figsize=(14, 11),
        gridspec_kw={"height_ratios": [1, 1], "hspace": 0.08},
    )

    # Host
    util_ax.plot(time, hardware_metrics["cpu_util"], color=COLORS[0], linewidth=2)
    mem_ax.plot(time, hardware_metrics["ram_mb"], color=COLORS[0], linewidth=2)
    handles = [Line2D([], [], color=COLORS[0], linewidth=2, label="Host CPU / RAM")]

    # GPUs
    for i, device in enumerate(gpus):
        color = COLORS[(i + 1) % len(COLORS)]
        util_ax.plot(time, as_float(device["sm_util"]), color=color, linewidth=2)
        mem_ax.plot(time, as_float(device["mem_mb"]), color=color, linewidth=2)
        mem_ax.axhline(device["memory_total_mb"], color=color, linestyle="-.", linewidth=1.5, alpha=0.8)
        handles.append(Line2D([], [], color=color, linewidth=2, label=f"GPU {device['index']} ({device['name']}) SM / memory"))
    handles.append(Line2D([], [], color="#555555", linestyle="-.", linewidth=1.5, label="GPU memory capacity"))
    handles += boundary_legend_handles(show_steps)

    util_ax.set_ylabel("Server utilization (%)\nCPU: % of one core", fontsize="small")
    mem_ax.set_ylabel("Server memory (MB)", fontsize="small")
    mem_ax.set_xlabel("Elapsed time (s)")

    util_peak = finite_max(hardware_metrics["cpu_util"] + [v for d in gpus for v in d["sm_util"]])
    mem_peak = finite_max(hardware_metrics["ram_mb"] + [v for d in gpus for v in d["mem_mb"]] + [d["memory_total_mb"] for d in gpus])

    mem_ax.set_xlim(left=0, right=max(time) if time else None)
    util_ax.set_ylim(bottom=0, top=util_peak * 1.15 if util_peak else None)
    mem_ax.set_ylim(bottom=0, top=mem_peak * 1.1 if mem_peak else None)

    draw_stage_lines(util_ax, runs, show_steps)
    draw_stage_lines(mem_ax, runs, show_steps, label_stages=False)

    mem_ax.legend(handles=handles, loc="upper center", bbox_to_anchor=(0.5, -0.14), ncol=min(len(handles), 3), fontsize="small", frameon=False)

    if title is not None:
        util_ax.set_title(title)

    plt.savefig(save_path, dpi="figure", bbox_inches="tight")
    plt.close()
    logging.info(f"Saved {save_path}")

def main(args):
    report = read_report(args.report_file)

    save_folder = args.output_dir if args.output_dir is not None else os.path.dirname(os.path.abspath(args.report_file))
    os.makedirs(save_folder, exist_ok=True)

    latency_key = args.latency_percentile
    runs = report.get("runs", [])
    multiple_runs = len(runs) > 1

    for run_idx, run in enumerate(runs):
        stages = [s for s in run["stages"] if s.get("aggregate")]
        if not stages:
            logging.warning(f"Run \"{run['name']}\" has no stages with results. Skipping.")
            continue

        for s in stages:
            if s["status"] != "completed":
                logging.warning(f"Run \"{run['name']}\", stage {s['stage_idx']} has status \"{s['status']}\". Plotting what it has.")

        reference_idx = find_reference_stage(stages, args.reference_stage)
        stage_series = [(stage_label(s), extract_stage_series(s, latency_key)) for s in stages]

        suffix = f"_{run['name']}" if multiple_runs else ""
        title = args.title if args.title is not None else (run["name"] if multiple_runs else None)

        logging.info(f"Plotting run \"{run['name']}\" ({len(stages)} stages, reference: {stage_series[reference_idx][0]}).")

        draw_ratio_plot(
            stage_series, reference_idx, "throughput",
            "Aggregate throughput (infer/s)",
            os.path.join(save_folder, f"throughput{suffix}.{args.img_type}"),
            title=title,
        )

        draw_ratio_plot(
            stage_series, reference_idx, "latency",
            f"{latency_key.upper()} latency (ms)",
            os.path.join(save_folder, f"latency_{latency_key}{suffix}.{args.img_type}"),
            title=title, logy=args.log_latency,
        )

    hardware_metrics = report.get("hardware_metrics")
    if hardware_metrics and hardware_metrics.get("elapsed_sec"):
        logging.info("Plotting resource usage.")
        save_path = os.path.join(save_folder, f"resource_usage.{args.img_type}")
        gpus = gpus_used_by_server(hardware_metrics)
        if gpus:
            draw_resource_plot_with_gpus(
                hardware_metrics, gpus, runs, save_path,
                title=args.title, show_steps=not args.no_step_lines,
            )
        else:
            draw_resource_plot(
                hardware_metrics, runs, save_path,
                title=args.title, show_steps=not args.no_step_lines,
            )
    else:
        logging.warning("No hardware metrics in report. Skipping resource usage plot.")

if (__name__ == "__main__"):
    parser = argparse.ArgumentParser(description="Plot throughput, latency and resource usage from a nereid-bench JSON report.")
    parser.add_argument("report_file", type=str, help="JSON report written by nereid-bench")
    parser.add_argument("--output-dir", type=str, default=None, help="Where to save plots (default: the report's directory)")
    parser.add_argument("--title", type=str, default=None, help="A title to put on the plots")
    parser.add_argument("--latency-percentile", type=str, default="p90",
                        choices=["p50", "p90", "p95", "p99", "p999", "mean", "min", "max"],
                        help="Which reported latency statistic to plot (default: p90)")
    parser.add_argument("--log-latency", action="store_true", help="Use a log scale for the latency axis")
    parser.add_argument("--reference-stage", type=int, default=None,
                        help="stage_idx to use as the ratio denominator (default: first single-client stage)")
    parser.add_argument("--no-step-lines", action="store_true", help="Don't mark batch size changes on the resource plot")
    parser.add_argument("--img-type", type=str, default="png", help="Image file extension (default: png)")
    parser.add_argument("--verbose", action="store_true", help="Enable debug-level logging")
    args = parser.parse_args()

    log_level = logging.DEBUG if args.verbose else logging.INFO
    logging.basicConfig(level=log_level, format="[%(asctime)s - %(module)s - %(levelname)s]: %(message)s")

    logging.info("Plotting nereid-bench report.")
    main(args)
    logging.info("Finished.")
