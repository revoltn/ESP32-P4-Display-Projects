#!/usr/bin/env python3
"""Analyse a console capture of the s1_usb_sd firmware (spikes S1 and S2).

Input: any text file that contains the firmware's machine-readable lines, mixed with
whatever else was on the console:

    T,seq,ms,opcode,lba,blocks,dur_us,err_hex,origin,flags_hex,resp_hex   one card command
    E,seq,ms,kind,text                                                    one event
    L,key=value,...                                                       "sd layout"

Produce them with "trace csv" (events + card commands of the ring), with "trace live on"
(printed as they happen) and with "sd layout". tools/console_log.py captures to a file.

Report:
  - totals, errors, latency percentiles;
  - WRITE BURSTS: host writes grouped by a quiet gap (--gap seconds, default 5, the
    design's starting value for "host idle"). For each burst: commands, megabytes,
    contiguous runs, which filesystem regions were touched, and the time from the last
    data write to the final metadata write. One motion clip should show up as one burst;
  - the gaps between host writes (what the idle threshold must exceed, code study A22);
  - host reads while nothing is being written (idle polling);
  - what the host did after each attach;
  - the event timeline (USB, SCSI, sense, marks).

The filesystem classification is a heuristic based on the "L," line: it knows where the
FAT and the cluster heap start, and treats a write of at least --data-kb (default 64)
contiguous kilobytes as file data. It does not parse directories. Whether a clip was
written to blink/.tmp/ and then renamed must be confirmed by looking at the card.

Standard library only.
"""

import argparse
import collections
import re
import sys

T_RE = re.compile(r"(?:^|[\s\]>])T,(\d+),(\d+)\.(\d{3}),(\d+),(\d+),(\d+),(\d+),([0-9a-fA-F]+),([UAT]),"
                  r"([0-9a-fA-F]+),([0-9a-fA-F]+)\s*$")
E_RE = re.compile(r"(?:^|[\s\]>])E,(\d+),(\d+)\.(\d{3}),([A-Za-z0-9_]+),(.*)$")
L_RE = re.compile(r"(?:^|[\s\]>])L,((?:[a-z_]+=[^,\s]*,?)+)\s*$")
ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")

F_ACMD, F_REJECTED, F_WRITE, F_READ, F_ERASE, F_PROTECT = 0x01, 0x02, 0x04, 0x08, 0x10, 0x20

Cmd = collections.namedtuple("Cmd", "seq t op lba blocks dur err origin flags")
Evt = collections.namedtuple("Evt", "seq t kind text")


BOOT_BANNER = "=== s1_usb_sd:"


def parse(path):
    """Return a list of sessions; a session is (commands, events, layout).

    Times are device milliseconds since boot (the firmware prints "ms.microseconds"). A new
    session starts at the firmware's boot banner, so a capture spanning reboots is split
    correctly, while repeated dumps of the same ring ("trace csv" twice, or "trace live"
    followed by a dump) stay in one session and are de-duplicated by sequence number and time.
    """
    sessions = []
    cmds, evts, layout = {}, {}, None

    def close():
        nonlocal cmds, evts, layout
        if cmds or evts:
            sessions.append((sorted(cmds.values(), key=lambda c: (c.t, c.seq)),
                             sorted(evts.values(), key=lambda e: (e.t, e.seq)), layout))
        cmds, evts = {}, {}

    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for raw in f:
            line = ANSI_RE.sub("", raw.rstrip("\r\n"))
            if BOOT_BANNER in line:
                close()  # the last "L," layout carries over: a reboot does not change the card
                continue
            m = T_RE.search(line)
            if m:
                t = int(m.group(2)) + int(m.group(3)) / 1000.0
                c = Cmd(int(m.group(1)), t, int(m.group(4)), int(m.group(5)), int(m.group(6)),
                        int(m.group(7)), int(m.group(8), 16), m.group(9), int(m.group(10), 16))
                cmds[(c.seq, round(c.t * 1000))] = c  # a dump may repeat what live mode printed
                continue
            m = E_RE.search(line)
            if m:
                t = int(m.group(2)) + int(m.group(3)) / 1000.0
                e = Evt(int(m.group(1)), t, m.group(4), m.group(5).strip())
                evts[(e.seq, round(e.t * 1000))] = e
                continue
            m = L_RE.search(line)
            if m:
                layout = {}
                for item in m.group(1).rstrip(",").split(","):
                    k, _, v = item.partition("=")
                    layout[k] = v
    close()
    return sessions


def pct(values, p):
    if not values:
        return 0
    s = sorted(values)
    return s[min(len(s) - 1, int(round(p / 100.0 * (len(s) - 1))))]


def fmt_t(t):
    return "%10.3f" % t


class Layout:
    def __init__(self, d):
        d = d or {}
        self.known = d.get("fs") in ("exfat", "fat32", "fat16")
        self.fs = d.get("fs", "unknown")
        geti = lambda k: int(d.get(k, "0") or 0)  # noqa: E731
        self.part_start = geti("part_start")
        self.fat_start = geti("fat_start")
        self.fat_end = self.fat_start + geti("fat_sectors")
        self.heap_start = geti("heap_start")
        self.cluster_sectors = max(1, geti("cluster_sectors"))
        self.root_cluster = geti("root_cluster")
        self.desc = ", ".join("%s=%s" % kv for kv in d.items()) if d else "none in the capture"

    def region(self, lba):
        if not self.known:
            return "?"
        if lba == 0 and self.part_start > 0:
            return "MBR"
        if lba < self.part_start:
            return "before-partition"
        if lba < self.fat_start:
            return "boot-region"
        if lba < self.fat_end:
            return "FAT"
        if lba < self.heap_start:
            return "between-FAT-and-heap"
        cluster = 2 + (lba - self.heap_start) // self.cluster_sectors
        if self.fs == "exfat" and self.root_cluster >= 2:
            if cluster == self.root_cluster:
                return "root-dir"
            if cluster < self.root_cluster:
                return "bitmap/upcase"
        elif self.fs == "fat32" and cluster == self.root_cluster:
            return "root-dir"
        return "heap"


def runs_of(writes):
    """Merge writes that continue where the previous one of the same run ended.
    Returns a list of [first_lba, blocks, t_first_ms, t_end_ms, commands]."""
    open_runs = {}  # next expected lba -> run
    done = []
    for c in writes:
        run = open_runs.pop(c.lba, None)
        if run is None:
            run = [c.lba, 0, c.t, c.t, 0]
            done.append(run)
        run[1] += c.blocks
        run[3] = c.t + c.dur / 1000.0  # dur is in microseconds
        run[4] += 1
        open_runs[c.lba + c.blocks] = run
    return done


def analyse(cmds, evts, layout_dict, args, out):
    lay = Layout(layout_dict)
    p = lambda s="": print(s, file=out)  # noqa: E731

    reads = [c for c in cmds if c.flags & F_READ and not c.flags & F_REJECTED]
    writes = [c for c in cmds if c.flags & F_WRITE and not c.flags & F_REJECTED]
    host_w = [c for c in writes if c.origin == "U"]
    host_r = [c for c in reads if c.origin == "U"]
    rejected = [c for c in cmds if c.flags & F_REJECTED]
    errors = [c for c in cmds if c.err and not c.flags & F_REJECTED and c.flags & (F_READ | F_WRITE | F_ERASE)]
    erases = [c for c in cmds if c.flags & F_ERASE and not c.flags & F_REJECTED]
    app_w = [c for c in writes if c.origin == "A"]

    t0 = min([c.t for c in cmds] + [e.t for e in evts]) if (cmds or evts) else 0.0
    t1 = max([c.t for c in cmds] + [e.t for e in evts]) if (cmds or evts) else 0.0
    p("span: %.3f s .. %.3f s device time (%.1f s), %d card commands, %d events" % (t0 / 1000, t1 / 1000,
                                                                                (t1 - t0) / 1000, len(cmds), len(evts)))
    p("layout: %s" % lay.desc)
    p()
    p("TOTALS")
    for label, lst in (("host reads ", host_r), ("host writes", host_w),
                       ("test writes", [c for c in writes if c.origin == "T"]),
                       ("app reads  ", [c for c in reads if c.origin == "A"])):
        if lst:
            durs = [c.dur for c in lst]
            p("  %s %7d commands %9.1f MB   latency us: median %d, p95 %d, p99 %d, max %d"
              % (label, len(lst), sum(c.blocks for c in lst) * 512 / 1048576.0, pct(durs, 50), pct(durs, 95),
                 pct(durs, 99), max(durs)))
    p("  erase commands: %d   refused by the write gate: %d   firmware-origin writes accepted: %d (must be 0)"
      % (len(erases), len(rejected), len(app_w)))
    p("  I/O errors: %d" % len(errors))
    for c in errors[:20]:
        p("    t=%s ms CMD%d lba %d +%d err 0x%x" % (fmt_t(c.t), c.op, c.lba, c.blocks, c.err))
    for c in rejected[:20]:
        p("    REFUSED t=%s ms CMD%d lba %d +%d" % (fmt_t(c.t), c.op, c.lba, c.blocks))

    # ---- write bursts
    gap_ms = args.gap * 1000.0
    data_blocks = args.data_kb * 2
    bursts = []
    for c in host_w:
        if bursts and c.t - (bursts[-1][-1].t + bursts[-1][-1].dur / 1000.0) < gap_ms:
            bursts[-1].append(c)
        else:
            bursts.append([c])
    p()
    p("WRITE BURSTS (host writes separated by at least %.1f s of write silence): %d" % (args.gap, len(bursts)))
    if bursts:
        p("    #   start ms    length s  cmds      MB  runs  data MB  meta writes  last data -> last write s   regions")
    summary = []
    for i, b in enumerate(bursts):
        runs = runs_of(b)
        data_runs = [r for r in runs if r[1] >= data_blocks]
        data_end = max((r[3] for r in data_runs), default=None)
        last_end = b[-1].t + b[-1].dur / 1000.0
        meta = [c for c in b if not any(r[0] <= c.lba < r[0] + r[1] for r in data_runs)]
        regions = collections.Counter(lay.region(c.lba) for c in meta)
        tail = (last_end - data_end) / 1000.0 if data_end is not None else float("nan")
        mb = sum(c.blocks for c in b) * 512 / 1048576.0
        data_mb = sum(r[1] for r in data_runs) * 512 / 1048576.0
        summary.append((i, b[0].t, (last_end - b[0].t) / 1000.0, len(b), mb, len(runs), data_mb, len(meta), tail))
        p("  %3d %s  %9.3f %5d %7.2f %5d %8.2f %12d %26.3f   %s"
          % (i, fmt_t(b[0].t), (last_end - b[0].t) / 1000.0, len(b), mb, len(runs), data_mb, len(meta), tail,
             " ".join("%s:%d" % kv for kv in sorted(regions.items())) or "-"))
    if args.detail is not None and 0 <= args.detail < len(bursts):
        b = bursts[args.detail]
        p()
        p("  burst %d in detail (runs in order of first write):" % args.detail)
        for r in runs_of(b):
            p("    t=%s ms  lba %10d  +%6d blocks (%8.1f KB)  %4d commands  %7.1f ms  %s%s"
              % (fmt_t(r[2]), r[0], r[1], r[1] / 2.0, r[4], r[3] - r[2], lay.region(r[0]),
                 "  DATA" if r[1] >= data_blocks else ""))
    clips = [s for s in summary if s[6] > 0]
    if clips:
        tails = [s[8] for s in clips]
        p()
        p("  bursts that contain file data: %d" % len(clips))
        p("  writes per burst: median %d, max %d;  megabytes: median %.2f, max %.2f"
          % (pct([s[3] for s in clips], 50), max(s[3] for s in clips), pct([s[4] for s in clips], 50),
             max(s[4] for s in clips)))
        p("  last data write -> last write of the burst (\"time to final metadata\"): median %.3f s, max %.3f s"
          % (pct(tails, 50), max(tails)))

    # ---- gaps
    gaps = []
    for a, b in zip(host_w, host_w[1:]):
        # t is when a command was issued, so a command that waited for the bus can start
        # "before" the previous one ended: clamp at 0
        gaps.append((max(0.0, b.t - (a.t + a.dur / 1000.0)), b.t))
    p()
    p("GAPS BETWEEN HOST WRITES: %d" % len(gaps))
    if gaps:
        limits = [(0.01, "<10ms"), (0.1, "<100ms"), (1, "<1s"), (2, "<2s"), (5, "<5s"), (10, "<10s"), (30, "<30s"),
                  (60, "<60s"), (120, "<120s"), (300, "<300s"), (float("inf"), ">=300s")]
        hist = collections.Counter()
        for g, _ in gaps:
            for lim, name in limits:
                if g / 1000.0 < lim:
                    hist[name] += 1
                    break
        p("  " + "  ".join("%s=%d" % (name, hist[name]) for _, name in limits))
        inside = sorted((g for g, _ in gaps if g < gap_ms), reverse=True)
        if inside:
            p("  longest gap INSIDE a burst: %.3f s (the idle threshold must stay above this; rule A22)"
              % (inside[0] / 1000.0))
        p("  ten longest gaps: " + ", ".join("%.1f s @%.0f ms" % (g / 1000.0, t)
                                               for g, t in sorted(gaps, reverse=True)[:10]))

    # ---- idle polling: host reads while no write happened within the last `gap`
    p()
    write_times = [c.t for c in host_w]
    idle_reads = []
    wi = 0
    for c in host_r:
        while wi + 1 < len(write_times) and write_times[wi + 1] <= c.t:
            wi += 1
        near = bool(write_times) and write_times[wi] <= c.t and c.t - write_times[wi] < gap_ms
        ahead = wi + 1 < len(write_times) and write_times[wi + 1] - c.t < gap_ms
        if not near and not ahead:
            idle_reads.append(c)
    span_min = max((t1 - t0) / 60000.0, 1e-9)
    p("HOST READS WHILE WRITE-IDLE (idle polling, clip read-back): %d commands, %.1f per minute over the capture"
      % (len(idle_reads), len(idle_reads) / span_min))
    if idle_reads:
        reg = collections.Counter(lay.region(c.lba) for c in idle_reads)
        p("  regions: " + " ".join("%s:%d" % kv for kv in reg.most_common()))
        top = collections.Counter(c.lba for c in idle_reads).most_common(8)
        p("  most-read block addresses: " + ", ".join("%d (x%d, %s)" % (lba, n, lay.region(lba)) for lba, n in top))
        rgaps = [b.t - a.t for a, b in zip(idle_reads, idle_reads[1:])]
        if rgaps:
            p("  interval between them: median %.0f ms, max %.0f ms" % (pct(rgaps, 50), max(rgaps)))

    # ---- after each attach
    attaches = [e for e in evts if e.kind == "USB" and e.text.startswith("ATTACHED")]
    if attaches:
        p()
        p("AFTER EACH ATTACH")
        for e in attaches:
            nxt = min((a.t for a in attaches if a.t > e.t), default=float("inf"))
            fr = next((c for c in host_r if e.t <= c.t < nxt), None)
            fw = next((c for c in host_w if e.t <= c.t < nxt), None)
            first = [c for c in cmds if c.origin == "U" and e.t <= c.t < nxt and c.flags & (F_READ | F_WRITE)][:12]
            p("  t=%s ms  %s" % (fmt_t(e.t), e.text))
            p("      first read %s, first write %s"
              % ("+%.0f ms" % (fr.t - e.t) if fr else "none", "+%.0f ms" % (fw.t - e.t) if fw else "none"))
            if first:
                p("      first accesses: " + " ".join("%s%d+%d(%s)" % ("W" if c.flags & F_WRITE else "R", c.lba,
                                                                         c.blocks, lay.region(c.lba)) for c in first))

    # ---- timeline
    p()
    p("EVENT TIMELINE (%d events%s)" % (len(evts), "" if args.all_events else "; --all-events also lists TEST UNIT READY"))
    burst_marks = [(b[0].t, "---- write burst %d starts (%d cmds, %.2f MB)" % (i, len(b), sum(c.blocks for c in b) * 512
                                                                              / 1048576.0)) for i, b in enumerate(bursts)]
    lines = [(e.t, "%-6s %s" % (e.kind, e.text)) for e in evts
             if args.all_events or not (e.kind == "SCSI" and e.text.startswith("00 "))]
    for t, text in sorted(lines + burst_marks):
        p("  %s ms  %s" % (fmt_t(t), text))
    unsupported = collections.Counter(e.text.split(" cdb ")[0] for e in evts if e.kind == "SCSI" and "UNSUPPORTED" in e.text)
    if unsupported:
        p()
        p("UNSUPPORTED SCSI COMMANDS (esp_tinyusb fails them; with a data phase the endpoint is stalled):")
        for name, n in unsupported.most_common():
            p("  %s  x%d" % (name, n))
    return summary


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("capture", help="console capture or CSV file")
    ap.add_argument("--gap", type=float, default=5.0, help="write silence that ends a burst, seconds (default 5)")
    ap.add_argument("--data-kb", type=int, default=64, help="contiguous KB that count as file data (default 64)")
    ap.add_argument("--detail", type=int, help="list the runs of this burst number")
    ap.add_argument("--session", type=int, help="analyse only this session (0 = first boot in the file)")
    ap.add_argument("--all-events", action="store_true", help="include TEST UNIT READY in the timeline")
    ap.add_argument("--bursts-csv", help="write the burst table to this CSV file")
    args = ap.parse_args()

    sessions = parse(args.capture)
    if not sessions:
        print("no T, / E, lines found in %s" % args.capture)
        return 2
    rows = []
    for n, (cmds, evts, layout) in enumerate(sessions):
        if args.session is not None and n != args.session:
            continue
        print("=" * 100)
        print("SESSION %d of %d" % (n, len(sessions)))
        for s in analyse(cmds, evts, layout, args, sys.stdout):
            rows.append((n,) + s)
        print()
    if args.bursts_csv:
        with open(args.bursts_csv, "w", encoding="utf-8", newline="\n") as f:
            f.write("session,burst,start_ms,length_s,commands,megabytes,runs,data_mb,meta_writes,last_data_to_last_write_s\n")
            for r in rows:
                f.write("%d,%d,%.3f,%.3f,%d,%.3f,%d,%.3f,%d,%.3f\n" % r)
        print("burst table written to %s" % args.bursts_csv)
    return 0


if __name__ == "__main__":
    sys.exit(main())
