#!/usr/bin/env python3
"""Read csv-logger files (a phone session directory) and answer the usual questions.

  analyze.py summary <dir>                      streams, rows, time span
  analyze.py rates   <dir> <dev> <name> [-c col,col] [--per 1.0]
                                                per-second rates of the counters of one stream
  analyze.py stages  <dir> --t0 <s> --t1 <s> [--dir r2g|g2r]
                                                AIR vs DROP split of a window (seconds on the rover
                                                or ground boot clock of the first stream in the window)
  analyze.py wall    <dir> <dev> <boot_us>      boot_us -> wall time through the krono stream

Files are <device>_<name>.<boot>.log.<NNN>. A stream is the files of one (device, name, boot) in
numeric order; the header of each file and the row that an on_change logger repeats at the start of
a rotated file are dropped; a last line without a newline (a power cut) is ignored. Stdlib only.
"""
import argparse
import csv
import glob
import io
import os
import re
import statistics
import sys

FILE_RE = re.compile(r"^(?P<dev>[A-Za-z0-9-]+?)_(?P<name>.+)\.(?P<boot>\d+)\.log\.(?P<n>\d+)$")


def load(directory):
    """{(device, name, boot): {'header': [...], 'rows': [[...], ...]}}"""
    files = {}
    for path in glob.glob(os.path.join(directory, "*.log.*")):
        m = FILE_RE.match(os.path.basename(path))
        if m:
            files.setdefault((m["dev"], m["name"], int(m["boot"])), []).append((int(m["n"]), path))
    streams = {}
    for key, entries in files.items():
        header, rows, last = None, [], None
        for _, path in sorted(entries):
            with open(path, "r", newline="") as f:
                text = f.read()
            if text and not text.endswith("\n"):
                text = text[: text.rfind("\n") + 1]  # drop the partial last line
            lines = list(csv.reader(io.StringIO(text)))
            if not lines:
                continue
            header = header or lines[0]
            for row in lines[1:]:
                if row == last:  # repeated at the start of a rotated file (on_change)
                    continue
                rows.append(row)
                last = row
        streams[key] = {"header": header or [], "rows": rows}
    return streams


def num(s):
    try:
        return int(s)
    except ValueError:
        try:
            return float(s)
        except ValueError:
            return None


def column(stream, name):
    """[(boot_us, value)] of one column, empty cells skipped."""
    h = stream["header"]
    if name not in h:
        return []
    i = h.index(name)
    out = []
    for row in stream["rows"]:
        if len(row) > i and row[i] != "":
            v, t = num(row[i]), num(row[0])
            if v is not None and t is not None:
                out.append((t, v))
    return out


def delta(stream, name, t0=None, t1=None):
    """Counter increase between the first and last sample in [t0, t1] (boot_us); None if < 2 samples."""
    pts = [(t, v) for t, v in column(stream, name) if (t0 is None or t >= t0) and (t1 is None or t <= t1)]
    if len(pts) < 2:
        return None
    return pts[-1][1] - pts[0][1]


def pick(streams, dev, name):
    """The stream of this device and name with the highest boot number."""
    c = [(k[2], v) for k, v in streams.items() if k[0] == dev and k[1] == name]
    return max(c, key=lambda x: x[0])[1] if c else None


def cmd_summary(a):
    for (dev, name, boot), s in sorted(load(a.dir).items()):
        t = [num(r[0]) for r in s["rows"] if r and num(r[0]) is not None]
        span = f"{(t[-1] - t[0]) / 1e6:9.1f} s" if len(t) > 1 else "        -  "
        print(f"{dev:5} {name:28} boot {boot:<8} rows {len(s['rows']):6}  span {span}  cols {len(s['header']) - 1}")


def cmd_rates(a):
    s = pick(load(a.dir), a.dev, a.name)
    if not s:
        sys.exit("no such stream")
    cols = a.c.split(",") if a.c else [c for c in s["header"][1:]]
    print("t_s," + ",".join(cols))
    series = {c: column(s, c) for c in cols}
    base = num(s["rows"][0][0]) if s["rows"] else 0
    n = min((len(v) for v in series.values() if v), default=0)
    for i in range(1, n):
        dt = (series[cols[0]][i][0] - series[cols[0]][i - 1][0]) / 1e6
        if dt <= 0:
            continue
        cells = [f"{(series[cols[0]][i][0] - base) / 1e6:.1f}"]
        for c in cols:
            cells.append(f"{(series[c][i][1] - series[c][i - 1][1]) / dt:.2f}")
        print(",".join(cells))


def wall_offset(streams, dev):
    """Median of wall_us - boot_us over the synced rows of the krono stream; None if there are none."""
    s = pick(streams, dev, "krono")
    if not s or "wall_us" not in s["header"]:
        return None
    h = s["header"]
    wi, si = h.index("wall_us"), h.index("synced") if "synced" in h else None
    offs = []
    for r in s["rows"]:
        if len(r) > wi and r[wi] != "" and (si is None or r[si] == "1"):
            offs.append(num(r[wi]) - num(r[0]))
    return statistics.median(offs) if offs else None


def cmd_wall(a):
    off = wall_offset(load(a.dir), a.dev)
    if off is None:
        sys.exit("no synced krono rows")
    print(int(a.boot_us + off))


# The AIR vs DROP split of the p4-bwtest skill, from the logged counters (rover r, ground g).
def stages(streams, sender, receiver, t0, t1, up_ids=(2,)):
    def d(dev, name, col):
        s = pick(streams, dev, name)
        return delta(s, col, t0, t1) if s else None

    on_air = d(sender, "c6_tx", "air_pkt")
    heard = d(receiver, "c6_rx", "air_pkt")
    filt = d(receiver, "c6_rx", "dropped_filter_mismatched")
    fcs = d(receiver, "l3_radio_stat", "radio_fcs_err_pkt")
    air = None
    if None not in (on_air, heard):
        air = on_air - (heard - (filt or 0)) + (fcs or 0)
    drops = {}
    for dev, items in ((sender, [("c6_tx", "dropped_tx_queue"), ("c6_tx", "dropped_wifi"),
                                 ("c6_tx", "dropped_invalid_frame"), ("l3_radio_stat", "radio_tx_drops"),
                                 ("l3_radio_stat", "tx_send_fail_mpdu"), ("proxy_stat", "ddown_drop")]),
                       (receiver, [("c6_rx", "dropped_rx_queue"), ("c6_rx", "dropped_send_failed"),
                                   ("c6_rx", "dropped_no_peer"), ("proxy_stat", "dup_evict"),
                                   ("proxy_stat", "dup_fail")])):
        for name, col in items:
            v = d(dev, name, col)
            if v:
                drops[f"{dev} {name}.{col}"] = v
    for uid in up_ids:
        for dev, col in ((sender, "tx_queue_drops"), (sender, "tx_expired_pkt"), (receiver, "rx_queue_evictions")):
            v = d(dev, f"l3_upstream_{uid}_stat", col)
            if v:
                drops[f"{dev} upstream {uid} {col}"] = v
    return {"on_air": on_air, "heard": heard, "filtered": filt, "fcs_err": fcs, "air_loss": air, "drops": drops}


def cmd_stages(a):
    streams = load(a.dir)
    sender, receiver = ("rov", "gnd") if a.dir_ == "r2g" else ("gnd", "rov")
    t0, t1 = int(a.t0 * 1e6), int(a.t1 * 1e6)
    r = stages(streams, sender, receiver, t0, t1, [int(x) for x in a.up.split(",")])
    print(f"{sender} -> {receiver}, boot_us {t0}..{t1}")
    for k in ("on_air", "heard", "filtered", "fcs_err"):
        print(f"  {k:10} {r[k]}")
    print(f"  AIR loss   {r['air_loss']}   (on_air - (heard - filtered) + fcs_err)")
    print(f"  DROP loss  {sum(r['drops'].values())}")
    for k, v in sorted(r["drops"].items()):
        print(f"    {k}: {v}")
    print("  note: the log upstream's own traffic (12) is in the totals; subtract or ignore it.")


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("summary")
    s.add_argument("dir")
    s.set_defaults(fn=cmd_summary)
    s = sub.add_parser("rates")
    s.add_argument("dir")
    s.add_argument("dev")
    s.add_argument("name")
    s.add_argument("-c")
    s.set_defaults(fn=cmd_rates)
    s = sub.add_parser("stages")
    s.add_argument("dir")
    s.add_argument("--t0", type=float, required=True)
    s.add_argument("--t1", type=float, required=True)
    s.add_argument("--dir", dest="dir_", choices=["r2g", "g2r"], default="r2g")
    s.add_argument("--up", default="2", help="upstream ids to include (default: 2, bwtest)")
    s.set_defaults(fn=cmd_stages)
    s = sub.add_parser("wall")
    s.add_argument("dir")
    s.add_argument("dev")
    s.add_argument("boot_us", type=int)
    s.set_defaults(fn=cmd_wall)
    a = p.parse_args(argv)
    a.fn(a)


if __name__ == "__main__":
    main()
