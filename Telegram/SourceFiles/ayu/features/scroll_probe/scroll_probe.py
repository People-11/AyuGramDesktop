"""Reads the scroll probe of a running AyuGram and explains every scroll.

  python scroll_probe.py              all scrolls still in the probe buffer
  python scroll_probe.py --watch      print each scroll as it finishes
  python scroll_probe.py --save F     also keep the raw data in F
  python scroll_probe.py --load F     analyze a saved file (for A/B)
  python scroll_probe.py --self-test

Stack names need AyuGram.pdb next to the exe that is running.
"""
import argparse
import bisect
import collections
import ctypes
import json
import os
import statistics
import time
import urllib.request

PORTS = range(7311, 7316)
QUIET_US = 300_000
KNOWN_EVENTS = {
    1: "Timer", 2: "MousePress", 5: "MouseMove", 12: "Paint", 13: "Move",
    14: "Resize", 17: "Show", 31: "Wheel", 43: "MetaCall", 50: "SockAct",
    52: "DeferredDelete", 76: "LayoutRequest", 77: "UpdateRequest",
}

Record = collections.namedtuple(
    "Record", "kind name type window start dur cycles v")


def parse_record(row):
    name = row[1].removeprefix("class ").removeprefix("struct ")
    return Record(row[0], name, *row[2:7], row[7:])


def quantiles(values):
    if not values:
        return "-"
    ordered = sorted(values)
    pick = lambda q: ordered[min(int(q * len(ordered)), len(ordered) - 1)]
    return "p50 %.1f  p95 %.1f  max %.1f ms (n=%d)" % (
        pick(.5) / 1e3, pick(.95) / 1e3, ordered[-1] / 1e3, len(ordered))


def fetch(port, path, since):
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    url = f"http://127.0.0.1:{port}/{path}?since={since}"
    with opener.open(url, timeout=10) as response:
        lines = response.read().decode("utf-8").splitlines()
    return json.loads(lines[0]), [json.loads(line) for line in lines[1:]]


def drain(port, path, since):
    rows = []
    while True:
        meta, part = fetch(port, path, since)
        rows += part
        since = meta["next"]
        if len(part) < 100:  # New rows keep coming while scrolling.
            return meta, rows


def find_port():
    for port in PORTS:
        try:
            fetch(port, "stacks", 1 << 62)
            return port
        except (OSError, ValueError, IndexError):
            continue
    raise SystemExit("No running AyuGram with the scroll probe was found.")


class Symbols:
    class Info(ctypes.Structure):
        _fields_ = [
            ("SizeOfStruct", ctypes.c_ulong), ("TypeIndex", ctypes.c_ulong),
            ("Reserved", ctypes.c_uint64 * 2), ("Index", ctypes.c_ulong),
            ("Size", ctypes.c_ulong), ("ModBase", ctypes.c_uint64),
            ("Flags", ctypes.c_ulong), ("Value", ctypes.c_uint64),
            ("Address", ctypes.c_uint64), ("Register", ctypes.c_ulong),
            ("Scope", ctypes.c_ulong), ("Tag", ctypes.c_ulong),
            ("NameLen", ctypes.c_ulong), ("MaxNameLen", ctypes.c_ulong),
            ("Name", ctypes.c_char * 1024)]

    def __init__(self):
        self.process = ctypes.c_void_p(0x5C011)
        self.bases = {}
        self.names = {}
        self.dll = None

    def load(self, path):
        if self.dll is None:
            self.dll = ctypes.WinDLL("dbghelp")
            self.dll.SymLoadModuleExW.restype = ctypes.c_uint64
            self.dll.SymLoadModuleExW.argtypes = [
                ctypes.c_void_p, ctypes.c_void_p, ctypes.c_wchar_p,
                ctypes.c_wchar_p, ctypes.c_uint64, ctypes.c_ulong,
                ctypes.c_void_p, ctypes.c_ulong]
            self.dll.SymFromAddr.argtypes = [
                ctypes.c_void_p, ctypes.c_uint64, ctypes.c_void_p,
                ctypes.c_void_p]
            self.dll.SymInitializeW.argtypes = [
                ctypes.c_void_p, ctypes.c_wchar_p, ctypes.c_int]
            self.dll.SymSetSearchPathW.argtypes = [
                ctypes.c_void_p, ctypes.c_wchar_p]
            self.dll.SymSetOptions(0x2)
            self.dll.SymInitializeW(self.process, None, False)
        self.dll.SymSetSearchPathW(self.process, os.path.dirname(path))
        base = 0x100000000 * (len(self.bases) + 1)
        return self.dll.SymLoadModuleExW(
            self.process, None, path, None, base, 0, None, 0)

    def name(self, path, offset):
        key = (path, offset)
        if key not in self.names:
            self.names[key] = self.resolve(path, offset)
        return self.names[key]

    def resolve(self, path, offset):
        fallback = "%s+0x%x" % (os.path.basename(path) or "?", offset)
        if not path or os.name != "nt":
            return fallback
        if path not in self.bases:
            self.bases[path] = self.load(os.path.normpath(path))
        info = self.Info(SizeOfStruct=88, MaxNameLen=1023)
        found = self.bases[path] and self.dll.SymFromAddr(
            self.process, self.bases[path] + offset, None, ctypes.byref(info))
        if not found:
            return fallback
        return "%s!%s" % (
            os.path.basename(path), info.Name.decode("utf-8", "replace"))


def split_scrolls(records):
    scrolls = []
    for record in records:
        if record.kind not in "MW":
            continue
        if scrolls and record.start - scrolls[-1][1] <= QUIET_US:
            scrolls[-1][1] = record.start
        else:
            scrolls.append([record.start, record.start])
    return [tuple(scroll) for scroll in scrolls]


def event_title(record):
    if record.kind == "L":
        return "work outside Qt events"
    kind = KNOWN_EVENTS.get(record.type, f"event {record.type}")
    return f"{record.name}/{kind}"


def outside_events(record):
    return max(record.dur - max(record.v[0], 0), 0)


def missed_cause(previous, frame, events, loops, ticks):
    begin, end = previous.start + previous.dur, frame.start + frame.dur
    inside = [e for e in events if begin <= e.start < frame.start]
    outside = sum(
        outside_events(l) for l in loops if begin <= l.start < end)
    parts = collections.Counter({
        "idle": frame.v[2] - previous.v[2],
        "paint": frame.v[0],
        "present/flush": frame.dur - frame.v[0],
        "work outside Qt events": outside,
    })
    for event in inside:
        parts[event_title(event)] += event.dur
    cause = parts.most_common(1)[0][0]
    if cause == "idle":
        ticked = any(begin <= t.start < frame.start for t in ticks)
        cause = "idle, ticks came" if ticked else "idle, no tick"
    return cause


def input_latencies(wheels, moves, frames):
    result = []
    for wheel in wheels:
        move = next((m for m in moves if m.start >= wheel.start), None)
        frame = move and next(
            (f for f in frames if f.start >= move.start), None)
        if frame and frame.start + frame.dur - wheel.start < QUIET_US:
            result.append(frame.start + frame.dur - wheel.start)
    return result


def judder(speeds):
    errors = []
    for i in range(2, len(speeds) - 2):
        middle = statistics.median(speeds[i - 2:i + 3])
        if abs(middle) >= 2:
            errors.append(abs(speeds[i] - middle) / abs(middle))
    return 100 * statistics.mean(errors) if errors else None


def analyze(records, stacks, updates, scroll, cycles_per_us, symbols):
    begin, end = scroll
    till = end + 50_000
    part = [r for r in records if r.start + r.dur >= begin and r.start <= till]
    of = lambda kinds: sorted(
        (r for r in part if r.kind in kinds), key=lambda r: r.start)
    moves, wheels, ticks, loops = of("M"), of("W"), of("T"), of("L")
    target = collections.Counter(w.name for w in wheels).most_common(1)
    out = ["=== scroll at %.1fs, %.0f ms, %s, %s ===" % (
        begin / 1e6, (end - begin) / 1e3,
        target[0][0] if target else "?",
        "no wheel" if not wheels
        else "touchpad" if any(w.v[1] or w.v[2] for w in wheels)
        else "wheel")]
    if not moves:
        return "\n".join(out + ["nothing moved"])
    window = collections.Counter(m.window for m in moves).most_common(1)[0][0]
    moves = [m for m in moves if m.window == window]
    frames = [f for f in of("F") if f.window == window and f.v[1]]
    events = of("E") + [f for f in of("F") if f.window != window]
    if len(frames) < 2:
        return "\n".join(out + ["too few frames"])

    vblanks = [v.start for v in of("V")]
    gaps = [b - a for a, b in zip(vblanks, vblanks[1:])]
    period = statistics.median(gaps) if gaps else 0
    steps, per_frame, causes, intervals = [], [], [], []
    shown = collections.Counter()
    repeated = 0
    for previous, frame in zip(frames, frames[1:]):
        # The animations move the content at the very start of its frame.
        since, till_ = previous.start + 300, frame.start + 300
        fresh = [m for m in moves if since <= m.start < till_]
        per_frame.append(len(fresh))
        if not fresh:
            repeated += frame.start - previous.start - previous.dur < 300
            continue
        done, was = frame.start + frame.dur, previous.start + previous.dur
        intervals.append(done - was)
        if not period:
            continue
        index = bisect.bisect_right(vblanks, done)
        step = index - bisect.bisect_right(vblanks, was)
        steps.append(step)
        shown[index] += sum(m.v[0] for m in fresh)
        if step >= 2:
            causes.append(
                (missed_cause(previous, frame, events, loops, ticks), step - 1))
    speeds = [shown[i] for i in range(min(shown), max(shown) + 1)] \
        if shown else []

    span = frames[-1].start + frames[-1].dur - frames[0].start - frames[0].dur
    idle = frames[-1].v[2] - frames[0].v[2]
    out.append("refresh       %s" % (
        "%.2f ms (%.0f Hz)" % (period / 1e3, 1e6 / period)
        if period else "unknown"))
    out.append("frame gap     " + quantiles(intervals))
    histogram = collections.Counter(min(s, 4) for s in steps)
    out.append("vblanks/frame " + "  ".join(
        f"{'4+' if k == 4 else k}: {histogram[k]}" for k in range(5)))
    histogram = collections.Counter(min(c, 4) for c in per_frame)
    out.append("moves/frame   " + "  ".join(
        f"{'4+' if k == 4 else k}: {histogram[k]}" for k in range(5)))
    still = per_frame.count(0)
    out.append("still frames  %d of %d (%.0f%%), %d right after another" % (
        still, len(per_frame), 100 * still / len(per_frame), repeated))
    uneven = judder(speeds)
    out.append("judder        " + (
        "-" if uneven is None else "%.0f%% off the local speed" % uneven))
    out.append("input->frame  " + quantiles(
        input_latencies(wheels, moves, frames)))
    out.append("anim tick gap " + quantiles([
        b.start - a.start for a, b in zip(ticks, ticks[1:])
        if b.start - a.start < 100_000]))
    out.append("main busy     %.0f%%" % (100 * (1 - idle / max(span, 1))))
    out.append("paint         " + quantiles([f.v[0] for f in frames]))
    out.append("present/flush " + quantiles([f.dur - f.v[0] for f in frames]))
    repaints = of("R")
    if repaints:
        out.append("paints outside frames: %d, %.1f ms" % (
            len(repaints), sum(r.dur for r in repaints) / 1e3))

    if causes:
        missed = collections.Counter()
        for cause, count in causes:
            missed[cause] += count
        out.append("missed vblanks by biggest cost in the gap:")
        out += ["  %4d  %s" % (n, c) for c, n in missed.most_common(8)]

    def top(title, rows):
        groups = collections.defaultdict(list)
        for name, dur, cycles in rows:
            groups[name].append((dur, cycles))
        if groups:
            out.append(title)
        ordered = sorted(
            groups.items(), key=lambda g: -sum(d for d, _ in g[1]))
        for name, list_ in ordered[:8]:
            total = sum(d for d, _ in list_)
            busy = sum(c for _, c in list_) / (cycles_per_us or 1)
            out.append("  %7.1f ms  max %5.1f  n %-4d%s  %s" % (
                total / 1e3, max(d for d, _ in list_) / 1e3, len(list_),
                " cpu %3.0f%%" % (100 * busy / max(total, 1)) if busy else "",
                name))

    top("paint by class (self, only >=0.1 ms):",
        [(p.name, p.v[0], 0) for p in of("PR")])
    top("other main thread work (only >=0.2 ms, low cpu = was waiting):",
        [(event_title(e), e.dur, e.cycles) for e in events]
        + [(event_title(l), outside_events(l), 0) for l in loops
            if outside_events(l) >= 1000])

    callers = collections.Counter()
    traced = [u for u in updates if begin <= u[1] <= till]
    for row in traced:
        names = [symbols.name(*frame) for frame in row[2:]]
        painting = any(
            "paintAndFlush" in name or "paintEvent" in name
            for name in names)
        callers[(painting, tuple(names[1:9]))] += 1
    if traced:
        out.append("QWidget::update() callers, traced 0.1 s of every 1 s:")
    for (painting, names), count in callers.most_common(6):
        out.append("  %5d  %s" % (
            count, "WHILE PAINTING" if painting else "not painting"))
        out += ["           " + name for name in names]

    stuck = collections.defaultdict(list)
    for row in stacks:
        if begin <= row[1] <= till:
            stuck[row[0]].append(row)
    longest = sorted(
        stuck.values(), key=lambda s: s[0][0] - s[-1][1])[:5]
    for samples in longest:
        common, count = collections.Counter(
            tuple(map(tuple, s[2:])) for s in samples).most_common(1)[0]
        out.append("stuck >=%.0f ms, this stack in %d of %d samples:" % (
            (samples[-1][1] - samples[0][0]) / 1e3, count, len(samples)))
        out += ["    " + symbols.name(*frame) for frame in common[:24]]
    return "\n".join(out)


def self_test():
    rows = []
    vblank, idle = 0, 0
    for i in range(20):
        late = 20_000 if i == 10 else 0
        vblank += 10_000 + late
        idle += 7_000
        rows.append(["M", "class List", 13, 1, vblank + 10, 0, 0, -10, 0])
        rows.append(["F", "class Window", 77, 1, vblank + 100, 3000, 0,
                     2000, 5, idle])
        rows.append(["V", "", 0, 0, vblank, 0, 0, 0, 0, 0])
        if late:
            rows += [["V", "", 0, 0, vblank - back, 0, 0, 0, 0, 0]
                     for back in (10_000, 20_000)]
        if i == 9:
            rows.append(["E", "class Hog", 43, 0, vblank + 4000,
                         20_000, 100, 0])
    rows.insert(0, ["W", "class List", 31, 1, 10_000, 0, 0, -120, 0, 0])
    records = [parse_record(row) for row in rows]
    scrolls = split_scrolls(records)
    assert scrolls == [(10_000, 220_010)], scrolls
    text = analyze(
        records, [[1, 15_000, ["", 16]]],
        [[1, 15_000, ["", 16], ["", 32]]], scrolls[0], 1, Symbols())
    for expected in (
            "10.00 ms (100 Hz)", "1: 18  2: 0  3: 1", "   2  Hog/MetaCall",
            "p50 2.0  p95 2.0", "p50 1.0  p95 1.0", ", List, wheel ===",
            "still frames  0 of 19", "not painting\n           ?+0x20",
            "    ?+0x10"):
        assert expected in text, (expected, text)
    print("ok")


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--watch", action="store_true")
    parser.add_argument("--save")
    parser.add_argument("--load")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    symbols = Symbols()
    if args.load:
        with open(args.load, encoding="utf-8") as file:
            data = json.load(file)
    else:
        port = find_port()
        data = {"records": [], "stacks": [], "updates": []}
    next_record = next_stack = next_update = 0
    shown = 0
    while True:
        if not args.load:
            meta, rows = drain(port, "records", next_record)
            next_record = meta["next"]
            data["records"] += rows
            meta, rows = drain(port, "stacks", next_stack)
            next_stack = meta["next"]
            data["stacks"] += rows
            meta, rows = drain(port, "updates", next_update)
            next_update = meta["next"]
            data["updates"] += rows
            data["now"] = meta["now"]
            data["cyclesPerUs"] = meta["cyclesPerUs"]
            if args.save:
                with open(args.save, "w", encoding="utf-8") as file:
                    json.dump(data, file)
        records = [parse_record(row) for row in data["records"]]
        for scroll in split_scrolls(records):
            finished = not args.watch or data["now"] - scroll[1] > 2 * QUIET_US
            if scroll[0] > shown and finished:
                shown = scroll[1]
                print(analyze(
                    records, data["stacks"], data["updates"], scroll,
                    data["cyclesPerUs"], symbols), flush=True)
                print()
        if not args.watch or args.load:
            return
        if not args.save:
            data["records"] = [r for r in data["records"] if r[4] > shown]
            for key in ("stacks", "updates"):
                data[key] = [s for s in data[key] if s[1] > shown]
        time.sleep(1)


if __name__ == "__main__":
    main()
