"""按同一组运行参数汇总 run.py 的 JSONL。每项报告各轮中位数 [最小值,最大值]。"""

import argparse
import csv
import json
import sys
from collections import defaultdict
from pathlib import Path
from statistics import median

GROUP = ("transport", "bytes", "concurrency", "rate", "count", "warmup", "mode", "version")
METRICS = (
    "warmup_errors", "success", "errors", "error_rate", "elapsed_s", "success_rps",
    "p50_us", "p95_us", "p99_us", "dispatch_p99_us", "queue_p99_us", "service_p99_us",
    "connections_at_start", "connections", "peak_inflight",
    "client_cpu_pct", "server_cpu_pct", "client_peak_rss_bytes", "server_peak_rss_bytes",
    "client_peak_handles", "server_peak_handles",
)


def describe(values):
    if not values:
        return ""
    low, high = min(values), max(values)
    if low == high:
        return f"{low:.9g}"
    return f"{median(values):.9g} [{low:.9g},{high:.9g}]"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jsonl", nargs="+", type=Path)
    groups = defaultdict(list)
    for path in parser.parse_args().jsonl:
        with path.open(encoding="utf-8-sig") as src:
            for line in src:
                row = json.loads(line)
                groups[tuple(row[k] for k in GROUP)].append(row)

    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow((*GROUP, "runs", "failed_runs", "runs_with_success", *METRICS))
    for group, rows in sorted(groups.items()):
        # 退出码 2 仍有完整的计量窗口。进程故障缺失的数据不能当成零。
        measured = [row for row in rows if row["exit_code"] in (0, 2)]
        counts = len(rows), len(rows) - len(measured), sum(r["success"] > 0 for r in measured)
        metrics = (describe([r[k] for r in measured if r[k] is not None]) for k in METRICS)
        writer.writerow((*group, *counts, *metrics))


if __name__ == "__main__":
    main()
