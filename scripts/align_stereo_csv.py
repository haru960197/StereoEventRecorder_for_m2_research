#!/usr/bin/env python3
"""
align_stereo_csv.py - ステレオ撮影で取得した Master/Slave CSV の時刻整合＆共通区間切り出しスクリプト

metavision_evt3_raw_file_decoder で変換した Master/Slave の CSV ファイルに対し、
1. 16.777216秒 (2^24 us) の EVT3 24bit タイムスタンプ境界跨ぎによるループ差を補正
   (.sync.json の wrap_loop_diff を優先し、未指定時は自動検出)
2. Master と Slave の共通時間区間 [common_start, common_end] のみを切り出し
3. --zero-origin 指定時は共通の common_start を両方から減算して 0 始まりに揃える

Usage (Single pair):
    python3 scripts/align_stereo_csv.py \
        --master-csv master/disgust_000.csv \
        --slave-csv slave/disgust_000.csv \
        --sync-json master/disgust_000.sync.json \
        --out-master aligned/master/disgust_000.csv \
        --out-slave aligned/slave/disgust_000.csv

Usage (Batch directory):
    python3 scripts/align_stereo_csv.py \
        --master-dir ./master_csv \
        --slave-dir ./slave_csv \
        --sync-dir ./recordings_master \
        --out-dir ./aligned_csv
"""

import argparse
import json
import sys
from pathlib import Path
from typing import Optional

EVT3_TIME_LOOP_US = 1 << 24  # 16,777,216 us


def scan_csv_time_range(csv_path: Path) -> tuple[list[str], Optional[int], Optional[int], int]:
    """CSVを走査してヘッダー行、最小・最大タイムスタンプ(us)、イベント数を返す。"""
    headers: list[str] = []
    t_min: Optional[int] = None
    t_max: Optional[int] = None
    count = 0

    with open(csv_path, "r", encoding="utf-8") as f:
        for line in f:
            stripped = line.strip()
            if not stripped:
                continue
            if stripped.startswith("%") or stripped.startswith("x,"):
                if count == 0:
                    headers.append(line.rstrip("\r\n"))
                continue
            parts = stripped.split(",")
            if len(parts) < 4:
                continue
            try:
                t = int(parts[3])
            except ValueError:
                continue
            if t_min is None or t < t_min:
                t_min = t
            if t_max is None or t > t_max:
                t_max = t
            count += 1

    return headers, t_min, t_max, count


def determine_wrap_loop_diff(
    m_range: tuple[Optional[int], Optional[int]],
    s_range: tuple[Optional[int], Optional[int]],
    sync_json_path: Optional[Path],
) -> tuple[int, str]:
    """wrap_loop_diff を .sync.json または重なり最大化ヒューリスティックから決定する。"""
    if sync_json_path is not None and sync_json_path.is_file():
        with open(sync_json_path, "r", encoding="utf-8") as f:
            meta = json.load(f)
        if "wrap_loop_diff" in meta:
            return int(meta["wrap_loop_diff"]), f"sync.json ({sync_json_path.name})"
        m_loop = meta.get("master", {}).get("start_wrap_loop")
        s_loop = meta.get("slave", {}).get("start_wrap_loop")
        if m_loop is not None and s_loop is not None:
            return int(s_loop) - int(m_loop), f"sync.json loops ({sync_json_path.name})"

    m_min, m_max = m_range
    s_min, s_max = s_range
    if m_min is None or m_max is None or s_min is None or s_max is None:
        return 0, "empty"

    best_k = 0
    best_overlap = -1
    for k in (0, 1, -1, 2, -2):
        offset = k * EVT3_TIME_LOOP_US
        ov = min(m_max, s_max + offset) - max(m_min, s_min + offset)
        if ov > best_overlap:
            best_overlap = ov
            best_k = k
    return best_k, "auto-detected"


def filter_and_write_csv(
    src_path: Path,
    dst_path: Path,
    headers: list[str],
    time_offset_us: int,
    common_start_us: int,
    common_end_us: int,
    zero_origin: bool,
) -> int:
    """共通区間のイベントだけを変換して出力CSVに書き出す。"""
    dst_path.parent.mkdir(parents=True, exist_ok=True)
    written = 0
    origin_shift = common_start_us if zero_origin else 0

    with open(src_path, "r", encoding="utf-8") as fin, open(dst_path, "w", encoding="utf-8") as fout:
        for h in headers:
            fout.write(h + "\n")

        for line in fin:
            stripped = line.strip()
            if not stripped or stripped.startswith("%") or stripped.startswith("x,"):
                continue
            parts = stripped.split(",")
            if len(parts) < 4:
                continue
            try:
                t_raw = int(parts[3])
            except ValueError:
                continue
            t_aligned = t_raw + time_offset_us
            if common_start_us <= t_aligned <= common_end_us:
                t_out = t_aligned - origin_shift
                fout.write(f"{parts[0]},{parts[1]},{parts[2]},{t_out}\n")
                written += 1

    return written


def align_pair(
    master_csv: Path,
    slave_csv: Path,
    out_master: Path,
    out_slave: Path,
    sync_json: Optional[Path],
    zero_origin: bool,
) -> dict:
    m_headers, m_min, m_max, m_count = scan_csv_time_range(master_csv)
    s_headers, s_min, s_max, s_count = scan_csv_time_range(slave_csv)

    if m_min is None or m_max is None or s_min is None or s_max is None:
        raise ValueError(
            f"Empty event CSV detected (master={m_count} events, slave={s_count} events)"
        )

    wrap_diff, source_label = determine_wrap_loop_diff(
        (m_min, m_max), (s_min, s_max), sync_json
    )
    slave_offset_us = wrap_diff * EVT3_TIME_LOOP_US

    common_start = max(m_min, s_min + slave_offset_us)
    common_end = min(m_max, s_max + slave_offset_us)

    if common_end <= common_start:
        raise ValueError(
            f"No temporal overlap between {master_csv.name} [{m_min}, {m_max}] "
            f"and {slave_csv.name} [{s_min + slave_offset_us}, {s_max + slave_offset_us}]"
        )

    m_written = filter_and_write_csv(
        master_csv, out_master, m_headers, 0, common_start, common_end, zero_origin
    )
    s_written = filter_and_write_csv(
        slave_csv, out_slave, s_headers, slave_offset_us, common_start, common_end, zero_origin
    )

    return {
        "file": master_csv.name,
        "wrap_loop_diff": wrap_diff,
        "source": source_label,
        "common_start_us": common_start,
        "common_end_us": common_end,
        "overlap_sec": (common_end - common_start) / 1e6,
        "master_events_in": m_count,
        "master_events_out": m_written,
        "slave_events_in": s_count,
        "slave_events_out": s_written,
    }


def main():
    parser = argparse.ArgumentParser(
        description="Align Master/Slave decoded EVT3 CSV files and trim to common timestamp overlap."
    )
    # Single-pair arguments
    parser.add_argument("--master-csv", type=Path, help="Input Master CSV file")
    parser.add_argument("--slave-csv", type=Path, help="Input Slave CSV file")
    parser.add_argument("--sync-json", type=Path, default=None, help="Optional .sync.json sidecar file")
    parser.add_argument("--out-master", type=Path, help="Output aligned Master CSV path")
    parser.add_argument("--out-slave", type=Path, help="Output aligned Slave CSV path")

    # Batch arguments
    parser.add_argument("--master-dir", type=Path, help="Directory containing Master CSV files")
    parser.add_argument("--slave-dir", type=Path, help="Directory containing Slave CSV files")
    parser.add_argument("--sync-dir", type=Path, default=None, help="Directory containing .sync.json files (default: --master-dir)")
    parser.add_argument("--out-dir", type=Path, help="Output directory (creates master/ and slave/ subdirs)")

    parser.add_argument(
        "--zero-origin",
        action="store_true",
        help="Subtract the common overlap start timestamp from both files so both begin at t=0 us.",
    )
    args = parser.parse_args()

    single_mode = args.master_csv is not None or args.slave_csv is not None
    batch_mode = args.master_dir is not None or args.slave_dir is not None

    if single_mode == batch_mode:
        parser.error("Specify either (--master-csv & --slave-csv) OR (--master-dir & --slave-dir).")

    if single_mode:
        if not args.master_csv or not args.slave_csv:
            parser.error("Both --master-csv and --slave-csv are required.")
        if args.out_master and args.out_slave:
            out_m, out_s = args.out_master, args.out_slave
        elif args.out_dir:
            out_m = args.out_dir / "master" / args.master_csv.name
            out_s = args.out_dir / "slave" / args.slave_csv.name
        else:
            parser.error("Specify (--out-master & --out-slave) or --out-dir.")

        sync_json = args.sync_json
        if sync_json is None:
            candidate = args.master_csv.with_suffix(".sync.json")
            if candidate.is_file():
                sync_json = candidate

        stats = align_pair(
            args.master_csv, args.slave_csv, out_m, out_s, sync_json, args.zero_origin
        )
        print(
            f"[OK] {stats['file']}: overlap={stats['overlap_sec']:.6f}s, "
            f"wrap_diff={stats['wrap_loop_diff']} ({stats['source']}), "
            f"master={stats['master_events_out']}/{stats['master_events_in']}, "
            f"slave={stats['slave_events_out']}/{stats['slave_events_in']}"
        )
        return

    # Batch mode
    if not args.master_dir or not args.slave_dir or not args.out_dir:
        parser.error("Batch mode requires --master-dir, --slave-dir, and --out-dir.")

    sync_dir = args.sync_dir if args.sync_dir is not None else args.master_dir
    master_files = sorted(args.master_dir.glob("*.csv"))
    if not master_files:
        print(f"[ERROR] No CSV files found in {args.master_dir}", file=sys.stderr)
        sys.exit(1)

    ok_count = 0
    err_count = 0
    for m_csv in master_files:
        s_csv = args.slave_dir / m_csv.name
        if not s_csv.is_file():
            print(f"[SKIP] Missing Slave CSV for {m_csv.name}", file=sys.stderr)
            err_count += 1
            continue

        sync_json = sync_dir / f"{m_csv.stem}.sync.json"
        if not sync_json.is_file():
            sync_json = None

        out_m = args.out_dir / "master" / m_csv.name
        out_s = args.out_dir / "slave" / s_csv.name
        try:
            stats = align_pair(m_csv, s_csv, out_m, out_s, sync_json, args.zero_origin)
            print(
                f"[OK] {stats['file']}: overlap={stats['overlap_sec']:.6f}s, "
                f"wrap_diff={stats['wrap_loop_diff']} ({stats['source']}), "
                f"master={stats['master_events_out']}/{stats['master_events_in']}, "
                f"slave={stats['slave_events_out']}/{stats['slave_events_in']}"
            )
            ok_count += 1
        except Exception as exc:
            print(f"[ERR] {m_csv.name}: {exc}", file=sys.stderr)
            err_count += 1

    print(f"\nCompleted: {ok_count} aligned, {err_count} skipped/failed.")
    if err_count > 0:
        sys.exit(1)


if __name__ == "__main__":
    main()
