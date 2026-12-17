#!/usr/bin/env python3
"""Capture and visualize ESPCamel /stat task runtime telemetry vs RTSP frame drops."""

import argparse
import datetime as dt
import json
import os
import signal
import sys
import tempfile
import threading
import time
from collections import defaultdict

if not os.environ.get("MPLCONFIGDIR"):
    cfg_dir = os.path.expanduser("~/.config/matplotlib")
    if not os.access(os.path.dirname(cfg_dir) or "/", os.W_OK):
        os.environ["MPLCONFIGDIR"] = tempfile.mkdtemp(prefix="mpl_")

import matplotlib
import websocket


def format_core(core_id):
    if core_id == 0:
        return "C0"
    if core_id == 1:
        return "C1"
    return "Any"


class RtspProbe:
    """Optional background RTSP reader recording host-side FPS and max inter-frame gap."""

    def __init__(self, uri):
        self.uri = uri
        self._stop = threading.Event()
        self._lock = threading.Lock()
        self._frames_in_bin = 0
        self._max_gap_ms = 0.0
        self._last_frame_t = None
        self._thread = threading.Thread(target=self._run, daemon=True)

    def start(self):
        os.environ["OPENCV_FFMPEG_CAPTURE_OPTIONS"] = (
            "rtsp_transport;udp|fflags;nobuffer|flags;low_delay|max_delay;0"
        )
        self._thread.start()

    def stop(self):
        self._stop.set()
        self._thread.join(timeout=2.0)

    def pop_interval(self):
        with self._lock:
            frames = self._frames_in_bin
            gap_ms = self._max_gap_ms
            self._frames_in_bin = 0
            self._max_gap_ms = 0.0
            return {"host_fps": frames, "host_max_gap_ms": round(gap_ms, 1)}

    def _run(self):
        import cv2

        cap = cv2.VideoCapture(self.uri, cv2.CAP_FFMPEG)
        cap.set(cv2.CAP_PROP_BUFFERSIZE, 1)
        if not cap.isOpened():
            print(f"[rtsp] Failed to open {self.uri}", file=sys.stderr)
            return
        print(f"[rtsp] Connected to {self.uri}")
        while not self._stop.is_set():
            ok, _ = cap.read()
            now = time.monotonic()
            if not ok:
                time.sleep(0.05)
                continue
            with self._lock:
                self._frames_in_bin += 1
                if self._last_frame_t is not None:
                    gap = (now - self._last_frame_t) * 1000.0
                    if gap > self._max_gap_ms:
                        self._max_gap_ms = gap
                self._last_frame_t = now
        cap.release()


def capture_live(args):
    ws_url = f"ws://{args.host}:{args.port}{args.path}"
    save_path = args.save or f"stats_capture_{dt.datetime.now().strftime('%Y%m%d_%H%M%S')}.jsonl"

    rtsp_probe = None
    if args.rtsp:
        rtsp_uri = f"rtsp://{args.host}:{args.rtsp_port}/mjpeg/1"
        rtsp_probe = RtspProbe(rtsp_uri)
        rtsp_probe.start()

    stop_requested = threading.Event()

    def handle_sigint(_sig, _frame):
        stop_requested.set()

    prev_handler = signal.signal(signal.SIGINT, handle_sigint)

    records = []
    start_t = time.monotonic()
    print(f"[stat] Connecting to {ws_url} (saving to {save_path})...")
    ws = websocket.create_connection(ws_url, timeout=5.0)
    ws.settimeout(1.0)
    print("[stat] Connected. Press Ctrl+C to stop and plot.")

    try:
        with open(save_path, "w", encoding="utf-8") as fh:
            while not stop_requested.is_set():
                if args.duration > 0 and (time.monotonic() - start_t) >= args.duration:
                    break
                try:
                    raw = ws.recv()
                except websocket.WebSocketTimeoutException:
                    continue
                except websocket.WebSocketConnectionClosedException:
                    print("[stat] WebSocket closed by target", file=sys.stderr)
                    break

                if not raw:
                    continue
                rec = json.loads(raw)
                if rtsp_probe is not None:
                    rec.update(rtsp_probe.pop_interval())

                fh.write(json.dumps(rec) + "\n")
                fh.flush()
                records.append(rec)

                top_tasks = [
                    t for t in rec.get("tasks", []) if not t["name"].startswith("IDLE")
                ][:3]
                top_str = ", ".join(
                    f"{t['name']}({format_core(t['core'])})={t['cpu_pct']:.1f}%"
                    for t in top_tasks
                )
                extra = (
                    f" | host_fps={rec['host_fps']} gap={rec['host_max_gap_ms']}ms"
                    if "host_fps" in rec
                    else ""
                )
                print(
                    f"t={rec['ts_ms']/1000.0:7.2f}s | sent={rec.get('frames_sent', 0):2d} "
                    f"drops={rec.get('frame_drops', 0):2d} cd={rec.get('cooldown_ms', 0):4d}ms"
                    f"{extra} | {top_str}"
                )
    finally:
        signal.signal(signal.SIGINT, prev_handler)
        try:
            ws.close()
        except Exception:
            pass
        if rtsp_probe is not None:
            rtsp_probe.stop()

    print(f"[stat] Captured {len(records)} samples to {save_path}")
    return records


def load_jsonl(path):
    records = []
    with open(path, "r", encoding="utf-8") as fh:
        for line in fh:
            line = line.strip()
            if line:
                records.append(json.loads(line))
    return records


def print_summary(records):
    if not records:
        return
    task_meta = {}
    task_cpu = defaultdict(list)
    total_sent = sum(r.get("frames_sent", 0) for r in records)
    total_drops = sum(r.get("frame_drops", 0) for r in records)
    total_cd = sum(r.get("cooldown_ms", 0) for r in records)

    for r in records:
        for t in r.get("tasks", []):
            name = t["name"]
            task_cpu[name].append(float(t["cpu_pct"]))
            meta = task_meta.setdefault(
                name,
                {
                    "core": t["core"],
                    "prio": t["prio"],
                    "min_stk": t["stack_min_b"],
                },
            )
            meta["min_stk"] = min(meta["min_stk"], t["stack_min_b"])
            meta["prio"] = t["prio"]
            meta["core"] = t["core"]

    print("\n=== Capture Summary ===")
    print(
        f"Samples: {len(records)} | Frames sent: {total_sent} | "
        f"Drop events: {total_drops} | Total cooldown: {total_cd} ms"
    )
    print(f"{'Task':<17} {'Core':<5} {'Prio':>4} {'Avg%':>7} {'Max%':>7} {'MinStk(B)':>10}")
    print("-" * 56)
    for name, vals in sorted(
        task_cpu.items(), key=lambda kv: sum(kv[1]) / len(kv[1]), reverse=True
    ):
        meta = task_meta[name]
        avg_pct = sum(vals) / len(vals)
        max_pct = max(vals)
        print(
            f"{name:<17} {format_core(meta['core']):<5} {meta['prio']:>4} "
            f"{avg_pct:>7.2f} {max_pct:>7.2f} {meta['min_stk']:>10d}"
        )


def plot_records(records, args):
    if not records:
        print("No records to plot.", file=sys.stderr)
        return 1

    headless = not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY")
    if args.no_show or headless:
        matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    t0_ms = records[0]["ts_ms"]
    times = [(r["ts_ms"] - t0_ms) / 1000.0 for r in records]
    frames_sent = [r.get("frames_sent", 0) for r in records]
    frame_drops = [r.get("frame_drops", 0) for r in records]
    cooldown_ms = [r.get("cooldown_ms", 0) for r in records]
    internal_kb = [r.get("heap", {}).get("internal_free", 0) / 1024.0 for r in records]
    has_host_rtsp = any("host_fps" in r for r in records)
    host_fps = [r.get("host_fps", 0) for r in records] if has_host_rtsp else None

    drop_event_times = []
    for r in records:
        for ev in r.get("drop_events", []):
            drop_event_times.append((ev["ts_ms"] - t0_ms) / 1000.0)

    # Aggregate task series across all samples.
    all_names = set()
    latest_meta = {}
    for r in records:
        for t in r.get("tasks", []):
            name = t["name"]
            all_names.add(name)
            latest_meta[name] = t

    series = {name: [0.0] * len(records) for name in all_names}
    core0_busy = [None] * len(records)
    core1_busy = [None] * len(records)
    unpinned_cpu = [0.0] * len(records)

    for idx, r in enumerate(records):
        for t in r.get("tasks", []):
            name = t["name"]
            pct = float(t["cpu_pct"])
            series[name][idx] = pct
            if name == "IDLE0":
                core0_busy[idx] = max(0.0, 100.0 - pct)
            elif name == "IDLE1":
                core1_busy[idx] = max(0.0, 100.0 - pct)
            if t["core"] not in (0, 1):
                unpinned_cpu[idx] += pct

    candidates = [
        name
        for name in all_names
        if args.include_idle or not name.startswith("IDLE")
    ]
    candidates.sort(key=lambda n: max(series[n]), reverse=True)
    selected = candidates[: args.top_n]

    fig, (ax_tasks, ax_drops, ax_cores) = plt.subplots(
        3, 1, figsize=(14, 10), sharex=True, gridspec_kw={"height_ratios": [2.2, 1.3, 1.3]}
    )
    fig.suptitle("ESPCamel Task Runtimes vs. RTSP Frame Drops (Time Domain)", fontsize=13)

    # Highlight intervals with drops and exact drop timestamps across all panels.
    for idx, drops in enumerate(frame_drops):
        if drops > 0:
            t_end = times[idx]
            t_start = times[idx - 1] if idx > 0 else max(0.0, t_end - 1.0)
            for ax in (ax_tasks, ax_drops, ax_cores):
                ax.axvspan(t_start, t_end, color="red", alpha=0.10)

    for i, t_drop in enumerate(drop_event_times):
        for ax in (ax_tasks, ax_drops, ax_cores):
            ax.axvline(
                t_drop,
                color="crimson",
                linestyle="--",
                linewidth=0.9,
                alpha=0.65,
                label="Drop event" if (ax is ax_drops and i == 0) else None,
            )

    # Panel 1: Top-N task CPU %
    for name in selected:
        meta = latest_meta[name]
        lbl = f"{name} ({format_core(meta['core'])}, p{meta['prio']}, stk={meta['stack_min_b']}B)"
        ax_tasks.plot(times, series[name], marker="o", markersize=3, linewidth=1.6, label=lbl)
    ax_tasks.set_ylabel("Task CPU (% of 1 core)")
    ax_tasks.grid(True, alpha=0.3)
    ax_tasks.legend(loc="upper left", bbox_to_anchor=(1.01, 1.0), fontsize=8)

    # Panel 2: Video FPS & Drops/Cooldown
    ax_drops.plot(times, frames_sent, color="tab:green", marker="o", markersize=3, label="ESP frames_sent/s")
    if has_host_rtsp:
        ax_drops.plot(times, host_fps, color="tab:blue", linestyle=":", marker="x", markersize=4, label="Host RTSP FPS")
    ax_drops.set_ylabel("Frames / s")
    ax_drops.grid(True, alpha=0.3)

    ax_cd = ax_drops.twinx()
    ax_cd.bar(times, cooldown_ms, width=0.35, color="tab:orange", alpha=0.45, label="Cooldown (ms)")
    ax_cd.plot(times, [d * 50 for d in frame_drops], color="crimson", linestyle="none", marker="^", markersize=6, label="Drops (x50)")
    ax_cd.set_ylabel("Cooldown (ms)")

    h1, l1 = ax_drops.get_legend_handles_labels()
    h2, l2 = ax_cd.get_legend_handles_labels()
    ax_drops.legend(h1 + h2, l1 + l2, loc="upper left", bbox_to_anchor=(1.06, 1.0), fontsize=8)

    # Panel 3: Per-Core busy % & internal heap
    if any(v is not None for v in core0_busy):
        ax_cores.plot(
            times,
            [v if v is not None else 0.0 for v in core0_busy],
            color="tab:purple",
            linewidth=1.6,
            label="Core 0 Busy %",
        )
    if any(v is not None for v in core1_busy):
        ax_cores.plot(
            times,
            [v if v is not None else 0.0 for v in core1_busy],
            color="tab:brown",
            linewidth=1.6,
            label="Core 1 Busy %",
        )
    ax_cores.plot(times, unpinned_cpu, color="tab:gray", linestyle="--", linewidth=1.2, label="Unpinned tasks %")
    ax_cores.set_ylabel("Core Busy (%)")
    ax_cores.set_xlabel("Time since capture start (s)")
    ax_cores.set_ylim(bottom=0)
    ax_cores.grid(True, alpha=0.3)

    ax_heap = ax_cores.twinx()
    ax_heap.plot(times, internal_kb, color="tab:cyan", linewidth=1.3, label="Internal free (KB)")
    ax_heap.set_ylabel("Internal Heap (KB)")

    hc1, lc1 = ax_cores.get_legend_handles_labels()
    hc2, lc2 = ax_heap.get_legend_handles_labels()
    ax_cores.legend(hc1 + hc2, lc1 + lc2, loc="upper left", bbox_to_anchor=(1.06, 1.0), fontsize=8)

    fig.tight_layout()

    out_path = args.out
    if out_path is None and (args.no_show or headless):
        out_path = f"stats_plot_{dt.datetime.now().strftime('%Y%m%d_%H%M%S')}.png"
    if out_path:
        fig.savefig(out_path, dpi=150, bbox_inches="tight")
        print(f"[plot] Saved figure to {out_path}")

    if not args.no_show and not headless:
        plt.show()
    return 0


def main():
    parser = argparse.ArgumentParser(
        description="Capture /stat WebSocket task telemetry and plot task runtimes vs frame drops."
    )
    parser.add_argument(
        "target",
        help="ESPCamel host/IP for live capture, or path to an existing .jsonl capture file",
    )
    parser.add_argument("--port", type=int, default=9000, help="WebSocket server port (default: 9000)")
    parser.add_argument("--path", default="/stat", help="WebSocket endpoint path (default: /stat)")
    parser.add_argument("--duration", type=float, default=0.0, help="Capture duration in seconds (0 = until Ctrl+C)")
    parser.add_argument("--save", help="Output JSONL path for live capture")
    parser.add_argument("--out", help="Save plot image (e.g. stats.png)")
    parser.add_argument("--top-n", type=int, default=8, help="Number of top tasks to plot (default: 8)")
    parser.add_argument("--include-idle", action="store_true", help="Include IDLE0/IDLE1 tasks in top-N chart")
    parser.add_argument("--rtsp", action="store_true", help="Also probe RTSP stream FPS/gaps on host")
    parser.add_argument("--rtsp-port", type=int, default=8554, help="RTSP server port (default: 8554)")
    parser.add_argument("--no-show", action="store_true", help="Do not open interactive window (save PNG only)")
    args = parser.parse_args()

    if os.path.isfile(args.target) or args.target.endswith(".jsonl"):
        if not os.path.isfile(args.target):
            parser.error(f"Capture file not found: {args.target}")
        records = load_jsonl(args.target)
    else:
        args.host = args.target
        records = capture_live(args)

    print_summary(records)
    return plot_records(records, args)


if __name__ == "__main__":
    sys.exit(main())
