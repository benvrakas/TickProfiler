#!/usr/bin/env python3
"""Turns a Tick Profiler session folder into a readable report.

Usage:
  python analyze.py <session folder>            e.g. .../Saved/Logs/TickProfiler/2026-11-18_12-00-00_server
  python analyze.py <TickProfiler folder>       picks the newest session in it
  python analyze.py <folder> --out report.md    also writes the report to a file
  python analyze.py <server folder> --pair <game folder>
                                                lines a server capture and a player's capture up by time:
                                                was a player's hitch the server's fault or their own PC's?

Only the Python standard library is used. The report is a starting point for diagnosis, not a verdict:
it points at where the frame time goes and flags host-side starvation, so a fix can be chosen on evidence.
"""
import csv
import glob
import json
import math
import os
import re
import statistics
import sys
from collections import Counter, defaultdict

# Phase-like columns in frames.csv that are not phases.
NOT_PHASES = {"period", "work", "idle", "gt", "rt", "rhi", "gpu"}
# Frame stages a rendering game has outside the world tick (0.2.0+).
GAME_STAGES = ("render_wait", "slate", "viewport", "blocking_load", "render_flush")
COMMON_REFRESH_HZ = (60, 75, 90, 100, 120, 144, 165, 170, 180, 200, 240, 360)


def parts(folder, base, ext):
    return sorted(glob.glob(os.path.join(folder, f"{base}.*.{ext}")))


def read_csv(folder, base):
    rows = []
    for path in parts(folder, base, "csv"):
        with open(path, newline="", encoding="utf-8", errors="replace") as handle:
            rows.extend(csv.DictReader(handle))
    return rows


def read_jsonl(folder, base):
    items = []
    for path in parts(folder, base, "jsonl"):
        with open(path, encoding="utf-8", errors="replace") as handle:
            for line in handle:
                line = line.strip()
                if line:
                    try:
                        items.append(json.loads(line))
                    except json.JSONDecodeError:
                        pass  # a line cut off by a crash
    return items


def num(row, key, default=0.0):
    try:
        return float(row.get(key, default))
    except (TypeError, ValueError):
        return default


def pct(part, whole):
    return 100.0 * part / whole if whole else 0.0


def find_session(path):
    if os.path.exists(os.path.join(path, "session.json")) or parts(path, "frames", "csv"):
        return path
    sessions = sorted(d for d in glob.glob(os.path.join(path, "*")) if os.path.isdir(d))
    if not sessions:
        sys.exit(f"No Tick Profiler session found in {path}")
    return sessions[-1]


def load_session(folder):
    session = {}
    session_path = os.path.join(folder, "session.json")
    if os.path.exists(session_path):
        with open(session_path, encoding="utf-8") as handle:
            session = json.load(handle)
    return {
        "folder": folder,
        "session": session,
        "frames": read_csv(folder, "frames"),
        "classes": read_csv(folder, "classes"),
        "hitches": read_jsonl(folder, "hitches"),
        "host": read_csv(folder, "host"),
        "net": read_csv(folder, "net"),
        "snapshots": read_jsonl(folder, "snapshots"),
        "marks": read_csv(folder, "marks"),
        "frametimes": read_jsonl(folder, "frametimes"),
        "render": read_csv(folder, "render"),
        "render_detail": read_csv(folder, "render_detail"),
        "render_census": read_jsonl(folder, "render_census"),
    }


def target_rate(session):
    """The capture's own target: a server's tick rate cap or a game's frame cap (0 = none)."""
    if "target_hz" in session:  # 0.2.0+
        return session.get("target_hz") or 0
    # 0.1.x wrote only the net driver's setting, which on a game (client) is the server's tick rate, not its target.
    return (session.get("net_server_max_tick_rate") or 0) if session.get("role") == "server" else 0


def phase_columns(frames):
    return [c[:-7] for c in frames[0].keys() if c.endswith("_avg_ms") and c[:-7] not in NOT_PHASES]


def has_render_times(frames):
    return bool(frames) and "gpu_avg_ms" in frames[0] and any(num(r, "gt_avg_ms") > 0 for r in frames)


# ---------------------------------------------------------------- frame-time lows

def merge_bins(frametimes):
    total = Counter()
    ratio = 1.02
    for item in frametimes:
        ratio = item.get("bin_ratio", ratio)
        for key, count in item.get("bins", {}).items():
            total[int(key)] += count
    return total, ratio


def bin_percentile(bins, ratio, fraction):
    """Frame time (ms) at the given fraction of frames, slowest last; within one bin width."""
    count = sum(bins.values())
    if not count:
        return 0.0
    rank = fraction * count
    seen = 0
    for index in sorted(bins):
        seen += bins[index]
        if seen >= rank:
            return math.sqrt(ratio ** index * ratio ** (index + 1))  # geometric middle of the bin
    return ratio ** (max(bins) + 1)


def time_share_slower(bins, ratio, ms):
    """Share of play time spent in frames slower than ms."""
    total = slow = 0.0
    for index, count in bins.items():
        mid = math.sqrt(ratio ** index * ratio ** (index + 1))
        total += mid * count
        if ratio ** index >= ms:
            slow += mid * count
    return pct(slow, total)


# ---------------------------------------------------------------- render verdict (rendering game)

def vsync_timeline(session, marks):
    """[(uptime_s, vsync_on)] from session.json and the 'render settings' marks."""
    render = session.get("render", {})
    timeline = [(0.0, str(render.get("r.VSync", "0")).strip() not in ("0", ""))]
    for row in marks:
        match = re.search(r"r\.VSync (\S+) -> (\S+)", row.get("text", ""))
        if match:
            timeline.append((num(row, "uptime_s"), match.group(2) != "0"))
    return timeline


def at_time(timeline, uptime):
    value = timeline[0][1]
    for when, state in timeline:
        if uptime >= when:
            value = state
    return value


def near_refresh(period_ms):
    return any(abs(period_ms - 1000.0 / hz) <= 0.03 * (1000.0 / hz) for hz in COMMON_REFRESH_HZ)


def verdict(row, vsync_on):
    """What limited this second's frame rate. Rules from the 2026-11-26 probe and the 2026-11-27 stage runs: when the
    game thread is the limit it barely waits for the render side; when the render side is the limit the wait is large.
    A stage taking 85%+ of the frame is named outright. A render-side-limited frame also runs about 1.5 ms longer than
    the GPU time even when the GPU is the limit (on the test PC the frame grew 1:1 with GPU time: +2.60 ms GPU gave
    +2.66 ms frame), so a stage that is clearly the largest (60%+ of the frame and 1.25x the next) is named
    "(probably)"."""
    period = num(row, "period_avg_ms")
    if period <= 0:
        return "?"
    idle = num(row, "idle_avg_ms")
    wait = num(row, "render_wait_avg_ms")
    gpu, rt, rhi = num(row, "gpu_avg_ms"), num(row, "rt_avg_ms"), num(row, "rhi_avg_ms")
    if idle >= 0.10 * period:
        return "frame cap"
    if wait < 0.10 * period:
        return "game thread (CPU)"
    if wait >= 0.15 * period:
        if vsync_on and near_refresh(period) and gpu < 0.85 * period:
            return "vsync"
        stages = sorted(((gpu, "GPU"), (rt, "render thread (CPU)"), (rhi, "RHI thread (CPU)")), reverse=True)
        (best, name), (second, _) = stages[0], stages[1]
        if best >= 0.85 * period:
            return name
        if best >= 0.60 * period and best >= 1.25 * second:
            return name[:-1] + ", probably)" if name.endswith(")") else name + " (probably)"
        return "render pipeline (no single stage)"
    return "mixed"


# ---------------------------------------------------------------- hitch causes

def hitch_cause(hitch, after_load):
    """The most likely cause of one hitch. Cause tags beat phases: a shader compile or a blocking load stalls the game
    thread inside whatever phase happens to run (seen: a 493 ms shader hitch inside TG_EndPhysics)."""
    work = hitch.get("work_ms", 0) or 1.0
    phases = dict(hitch.get("phases", {}))
    if hitch.get("shader_hitches"):
        return "shader compile"
    if phases.get("blocking_load", 0) >= 0.25 * work:
        return "blocking load" + (" (after a map load)" if after_load else "")
    if phases.get("render_flush", 0) >= 0.25 * work:
        return "render flush"
    if hitch.get("gc_ms", 0) >= 0.25 * work:
        return "garbage collection"
    if phases.get("save", 0) >= 0.25 * work:
        return "save"
    if phases.get("render_wait", 0) >= 0.5 * work:
        return "waiting for the render side"
    items = {k: v for k, v in phases.items() if k != "world"}
    if hitch.get("untimed_ms"):
        items["untimed"] = hitch["untimed_ms"]
    if not items:
        return "?"
    biggest = max(items, key=items.get)
    return f"phase {biggest}" + (" (after a map load)" if after_load else "")


def load_ends(marks):
    return [num(r, "uptime_s") for r in marks if r.get("text", "").startswith("map load ")]


# ---------------------------------------------------------------- report

def report(data, say):
    session, frames, classes, hitches = data["session"], data["frames"], data["classes"], data["hitches"]
    host, net, snapshots, marks, frametimes = data["host"], data["net"], data["snapshots"], data["marks"], data["frametimes"]
    folder = data["folder"]
    game = session.get("role") == "game"
    rate_word, unit = ("Frame rate", "fps") if game else ("Tick rate", "Hz")

    say(f"# Tick Profiler report: {os.path.basename(os.path.normpath(folder))}")
    say("")
    host_info = session.get("host", {})
    target = target_rate(session)
    say("## Session")
    say(f"- Role: {session.get('role', '?')}, platform {session.get('platform', '?')}, map {session.get('map', '?')}, mod {session.get('mod_version', '?')}")
    if game:
        render = session.get("render", {})
        say(f"- Frame cap: {f'{target:g} fps' if target else 'none'} (t.MaxFPS); VSync {render.get('r.VSync', '?')}")
        if render:
            say(f"- Renderer: {render.get('rhi', '?')} on {render.get('adapter', '?')} (driver {render.get('driver', '?')}), {render.get('resolution', '?')}, "
                f"screen percentage {render.get('r.ScreenPercentage', '?')}, DLSS {render.get('r.NGX.DLSS.Enable', 'n/a')}, FSR {render.get('r.FidelityFX.FSR.Enabled', 'n/a')}, "
                f"XeSS {render.get('r.XeSS.Enabled', 'n/a')}, frame generation {render.get('r.Streamline.DLSSG.Enable', 'n/a')} "
                "(when the world started; the game may apply its own settings a moment later: see 'render settings' under Marks)")
        if session.get("net_server_max_tick_rate"):
            say(f"- Connected to a server whose tick rate setting is {session.get('net_server_max_tick_rate')} Hz (the server's, not this game's target).")
    else:
        say(f"- Target tick rate (NetServerMaxTickRate): {target or 'n/a'}; MaxClientRate {session.get('max_client_rate', '?')}, MaxInternetClientRate {session.get('max_internet_client_rate', '?')}")
    say(f"- CPU: {host_info.get('cpu_brand', '?')}; cores physical/logical {host_info.get('cores_physical', '?')}/{host_info.get('cores_logical', '?')}, "
        f"allowed by affinity {host_info.get('cpus_allowed_by_affinity', '?')}, cgroup CPU quota {host_info.get('cgroup_cpu_quota_cores', 'n/a')} cores, "
        f"task-graph workers {host_info.get('taskgraph_worker_threads', '?')}")
    say(f"- Memory: {host_info.get('total_physical_mb', 0):.0f} MB total, cgroup limit {host_info.get('cgroup_mem_limit_mb', 'n/a')} MB")
    if session.get("mods"):
        say(f"- Mods: {', '.join(session['mods'])}")
    if session.get("ticks_on_game_thread_only"):
        say("- Actor and component ticks all run on the game thread here (the engine does this on every dedicated server), "
            "so their time adds directly to the frame; per-core speed matters more than core count for them.")
    quota = host_info.get("cgroup_cpu_quota_cores") or 0
    logical = host_info.get("cores_logical") or 0
    if quota and logical and quota < logical:
        say(f"- **Note:** the container may use {quota:g} cores but the engine sees {logical}; it sizes its worker pool for {logical}, "
            "so parallel work (factory tick, physics) competes for a much smaller CPU budget.")
    say("")

    if frames:
        seconds = len(frames)
        hz = [num(r, "tick_hz") for r in frames]
        work = [num(r, "work_avg_ms") for r in frames]
        say(f"## {rate_word}")
        say(f"- {seconds} seconds recorded (map loads left out). Average {statistics.mean(hz):.1f} {unit}, median {statistics.median(hz):.1f}, worst second {min(hz):.1f}.")
        bins, ratio = merge_bins(frametimes)
        if bins:
            p99, p999 = bin_percentile(bins, ratio, 0.99), bin_percentile(bins, ratio, 0.999)
            say(f"- Lows over {sum(bins.values())} frames: 1% low {1000.0 / p99:.1f} {unit} (99th percentile frame {p99:.1f} ms), "
                f"0.1% low {1000.0 / p999:.1f} {unit} (99.9th percentile {p999:.1f} ms).")
            say(f"- Time spent in frames slower than 33 ms: {time_share_slower(bins, ratio, 33.3):.1f}%; slower than 50 ms: {time_share_slower(bins, ratio, 50.0):.1f}%; "
                f"slower than 100 ms: {time_share_slower(bins, ratio, 100.0):.1f}%.")
        if target:
            for share in (0.9, 0.5, 0.25):
                below = sum(1 for h in hz if h < target * share)
                say(f"- Below {share:.0%} of target ({target * share:.1f} {unit}): {pct(below, seconds):.1f}% of seconds")
        say(f"- Frame work (excluding the frame-cap sleep): average {statistics.mean(work):.1f} ms; per-second p95 {statistics.quantiles(work, n=20)[-1] if len(work) >= 20 else max(work):.1f} ms; worst frame {max(num(r, 'work_max_ms') for r in frames):.1f} ms")
        idle = statistics.mean(num(r, "idle_avg_ms") for r in frames)
        if game:
            say(f"- Idle (sleeping for the frame cap): {idle:.1f} ms/frame.")
        else:
            say(f"- Idle (sleeping to hold the tick rate): {idle:.1f} ms/frame. Near zero means the server never catches up; the work itself is the limit.")
        say("")

        if has_render_times(frames):
            vsync = vsync_timeline(session, marks)
            verdicts = Counter()
            by_verdict = defaultdict(list)
            for row in frames:
                v = verdict(row, at_time(vsync, num(row, "uptime_s")))
                verdicts[v] += 1
                by_verdict[v].append(row)
            say("## What limits the frame rate (per second)")
            say("| limited by | share of seconds | fps | frame ms | game thread | render thread | RHI thread | GPU | waiting for render side |")
            say("|---|---:|---:|---:|---:|---:|---:|---:|---:|")
            for v, count in verdicts.most_common():
                rows = by_verdict[v]
                mean = lambda key: statistics.mean(num(r, key) for r in rows)
                say(f"| {v} | {pct(count, seconds):.0f}% | {mean('tick_hz'):.0f} | {mean('period_avg_ms'):.2f} | {mean('gt_avg_ms'):.2f} | {mean('rt_avg_ms'):.2f} | "
                    f"{mean('rhi_avg_ms'):.2f} | {mean('gpu_avg_ms'):.2f} | {mean('render_wait_avg_ms'):.2f} |")
            say("")
            say("How to read this: the game thread waits for the render side at the end of every frame. When that wait is near zero, "
                "the game thread (game logic, Slate, scene setup) is the limit, and the phase and class tables below say where its time goes. "
                "When the wait is large, the render side is the limit. A stage taking 85% or more of the frame is named outright. "
                "\"probably\" marks a stage that is clearly the largest (60%+ of the frame and 1.25x the next): even a GPU-limited frame runs a little "
                "longer than the GPU time, because the GPU briefly waits for each new frame's work (about 1.5 ms on the test PC), so at high frame rates "
                "the 85% mark is never reached. \"render pipeline (no single stage)\" means no stage stands out. "
                "Lower settings or resolution usually still help, but no single stage is to blame. "
                "With a frame cap the GPU can clock down, so its time then reads high without being the limit. Thread and GPU times are the engine's own; "
                "the render side's trail the game thread by 1-2 frames.")
            say("")

        say("## Where the frame time goes (average ms per frame over the session)")
        phase_cols = phase_columns(frames)
        totals = {c: statistics.mean(num(r, c + "_avg_ms") for r in frames) for c in phase_cols}
        worst = {c: max(num(r, c + "_max_ms") for r in frames) for c in phase_cols}
        avg_work = statistics.mean(work) or 1.0
        say("| phase | avg ms/frame | share of work | worst frame ms |")
        say("|---|---:|---:|---:|")
        for column, value in sorted(totals.items(), key=lambda kv: -kv[1]):
            if value >= 0.01 or worst[column] >= 1.0:
                say(f"| {column} | {value:.2f} | {pct(value, avg_work):.0f}% | {worst[column]:.1f} |")
        say("")
        say("Nesting: `world` contains the tick groups (`tg_*`), timers, tickables, latent actions, streaming, net send/receive and GC. "
            "`factory` and the actor/component ticks run inside a tick group. `net_replicate` runs inside `net_send`. Shares therefore overlap; compare siblings. "
            "Outside `world`: `core_ticker` (HTTP, the server API, online services) and, in a game, `render_wait`, `slate` and `viewport`. "
            "`blocking_load` and `render_flush` can run inside or outside another phase. "
            "`untimed` is game-thread work outside every timed phase, so the outermost phases plus `untimed` add up to all frame work.")
        actor = statistics.mean(num(r, "actor_gt_ms") for r in frames)
        actor_w = statistics.mean(num(r, "actor_worker_ms") for r in frames)
        comp = statistics.mean(num(r, "comp_gt_ms") for r in frames)
        comp_w = statistics.mean(num(r, "comp_worker_ms") for r in frames)
        say(f"- Actor ticks: {actor:.2f} ms/frame on the game thread, {actor_w:.2f} on workers; component ticks {comp:.2f} / {comp_w:.2f}.")
        if not game:
            say(f"- Replication: {statistics.mean(num(r, 'repl_ms') for r in frames):.2f} ms/frame, {statistics.mean(num(r, 'repl_actors') for r in frames):.0f} actor updates/s, "
                f"{statistics.mean(num(r, 'repl_kbits') for r in frames):.0f} kbit/s.")
        if "recv_ms" in frames[0]:
            # Level 2 only; sessions from before 0.2.0 have no such columns.
            recv = [num(r, "recv_ms") for r in frames]
            new_actors = sum(num(r, "recv_new_actors") for r in frames)
            busiest = max(frames, key=lambda r: num(r, "recv_ms"))
            say(f"- Network receive (processing received actor data): {statistics.mean(recv):.2f} ms/frame avg, busiest second "
                f"{num(busiest, 'recv_ms'):.2f} ms/frame at {num(busiest, 'uptime_s'):.0f} s; {new_actors:.0f} actors spawned from received data"
                + (" (in a game: actors coming into range or sent on joining, such as vehicles, creatures and players. Lightweight buildings such as foundations and walls are not actors and are not counted)." if game else "."))
        gcs = sum(num(r, "gc_count") for r in frames)
        say(f"- Garbage collections: {gcs:.0f}; players (max) {max(num(r, 'players') for r in frames):.0f}.")
        if "shader_hitches" in frames[0]:
            shader = sum(num(r, "shader_hitches") for r in frames)
            shader_frames = sum(num(r, "shader_hitch_frames") for r in frames)
            if shader:
                say(f"- Shader compile hitches: {shader:.0f} in {shader_frames:.0f} frames (longest {max(num(r, 'shader_hitch_max_ms') for r in frames):.0f} ms). "
                    "Several compiles in one frame overlap, so count frames, not milliseconds. They are worst on first visits to new areas and after driver or game updates.")
        say("")

        say("## Worst minutes")
        minutes = defaultdict(list)
        for row in frames:
            minutes[int(num(row, "uptime_s") // 60)].append(row)
        ranked = sorted(minutes.items(), key=lambda kv: statistics.mean(num(r, "tick_hz") for r in kv[1]))[:5]
        for minute, rows in ranked:
            biggest = max(phase_cols, key=lambda c: statistics.mean(num(r, c + "_avg_ms") for r in rows) if c != "world" else -1)
            say(f"- minute {minute} ({rows[0].get('time_utc', '?')[:19]}Z): {statistics.mean(num(r, 'tick_hz') for r in rows):.1f} {unit}, "
                f"work {statistics.mean(num(r, 'work_avg_ms') for r in rows):.1f} ms, biggest phase {biggest}, players {max(num(r, 'players') for r in rows):.0f}")
        say("")

    if classes:
        say("## Top classes over the session (average ms per second)")
        acc = defaultdict(lambda: [0.0, 0.0, 0.0, 0.0, 0.0])
        total_window = defaultdict(float)
        for row in classes:
            key = (row["kind"], row["class"], row["origin"])
            window = num(row, "window_s")
            acc[key][0] += num(row, "total_ms_per_s") * window
            acc[key][1] += num(row, "gt_ms_per_s") * window
            acc[key][2] += num(row, "calls_per_s") * window
            acc[key][3] = max(acc[key][3], num(row, "max_frame_ms"))
            acc[key][4] += num(row, "new_actors_per_s") * window  # net_receive rows only; 0 or absent otherwise
        windows = {}
        for row in classes:
            windows[(row["uptime_s"], row["kind"])] = num(row, "window_s")
        for (uptime, kind), window in windows.items():
            total_window[kind] += window
        say("| # | kind | class | origin | ms/s | of which game thread | calls/s | worst frame ms |")
        say("|---:|---|---|---|---:|---:|---:|---:|")
        # Rank by the same per-second value that is printed (each kind is averaged over the windows it appears in).
        ranked = sorted(acc.items(), key=lambda kv: -kv[1][0] / (total_window[kv[0][0]] or 1.0))[:30]
        for rank, ((kind, name, origin), values) in enumerate(ranked, 1):
            span = total_window[kind] or 1.0
            say(f"| {rank} | {kind} | {name} | {origin} | {values[0] / span:.2f} | {values[1] / span:.2f} | {values[2] / span:.0f} | {values[3]:.1f} |")
        received = sorted(((key, values) for key, values in acc.items() if key[0] == "net_receive"),
                          key=lambda kv: -kv[1][0])[:10]
        if received:
            say("")
            say("Network receive by class (on a game client, what actors coming into range cost). Totals count only the windows where "
                "the class was among the top classes written to classes.csv, so they are lower bounds:")
            for (kind, name, origin), values in received:
                say(f"- {name} [{origin}]: {values[0] / 1000:.2f} s total, {values[4]:.0f} spawned, worst frame {values[3]:.1f} ms")
        by_origin = Counter()
        for (kind, name, origin), values in acc.items():
            by_origin[origin] += values[0] / (total_window[kind] or 1.0)
        say("")
        say("By origin (FactoryGame/Engine = native code, Game = base-game Blueprints, anything else = that mod): "
            + ", ".join(f"{origin} {value:.1f} ms/s" for origin, value in by_origin.most_common(10)))
        say("")

    if hitches:
        say(f"## Hitches ({len(hitches)})")
        loads = load_ends(marks)
        causes = Counter()
        dominant = Counter()
        top_classes = Counter()
        for hitch in hitches:
            uptime = hitch.get("uptime_s", 0)
            after_load = any(0 <= uptime - end <= 10.0 for end in loads)
            causes[hitch_cause(hitch, after_load)] += 1
            phases = {k: v for k, v in hitch.get("phases", {}).items() if k != "world"}
            if hitch.get("untimed_ms"):
                phases["untimed"] = hitch["untimed_ms"]
            if phases:
                dominant[max(phases, key=phases.get)] += 1
            for entry in hitch.get("top", [])[:3]:
                top_classes[f"{entry['class']} ({entry['kind']})"] += 1
        say("- Most likely cause: " + ", ".join(f"{k} x{v}" for k, v in causes.most_common(10)))
        say("- Largest phase in each hitch: " + ", ".join(f"{k} x{v}" for k, v in dominant.most_common(8)))
        say("- Classes most often among a hitch's top 3: " + ", ".join(f"{k} x{v}" for k, v in top_classes.most_common(8)))
        say(f"- Hitches with a garbage collection: {sum(1 for h in hitches if h.get('gc_count'))}; with a save: {sum(1 for h in hitches if h.get('phases', {}).get('save'))}")
        worst = sorted(hitches, key=lambda h: -h.get("work_ms", 0))[:5]
        for hitch in worst:
            items = dict(hitch.get("phases", {}))
            if hitch.get("untimed_ms"):
                items["untimed"] = hitch["untimed_ms"]
            phases = sorted(((k, v) for k, v in items.items() if k != "world"), key=lambda kv: -kv[1])[:4]
            shader = f" [shader x{hitch['shader_hitches']}]" if hitch.get("shader_hitches") else ""
            say(f"  - {hitch.get('time_utc', '?')[:19]}Z {hitch.get('work_ms', 0):.0f} ms{shader}: " + ", ".join(f"{k} {v:.0f}" for k, v in phases))
        say("")

    if host:
        say("## Host")
        cpu = [num(r, "proc_cpu_pct") for r in host]
        steal = [num(r, "steal_pct") for r in host]
        throttled = [num(r, "cg_throttled_ms") for r in host]
        avail = [num(r, "avail_phys_mb") for r in host]
        say(f"- Process CPU: average {statistics.mean(cpu):.0f}% of one core, max {max(cpu):.0f}%")
        say(f"- System busy {statistics.mean(num(r, 'sys_busy_pct') for r in host):.0f}%, steal {statistics.mean(steal):.1f}% avg / {max(steal):.1f}% max, "
            f"iowait {statistics.mean(num(r, 'iowait_pct') for r in host):.1f}%")
        say(f"- cgroup throttling: {sum(1 for t in throttled if t > 0)} of {len(host)} seconds throttled, {sum(throttled) / 1000:.1f} s in total")
        windows_old = session.get("platform") == "Windows" and "commit_mb" not in host[0]
        swap = max(num(r, "swap_mb") for r in host)
        memory = f"- Memory: RSS max {max(num(r, 'rss_mb') for r in host):.0f} MB, available min {min(avail):.0f} MB"
        if "commit_mb" in host[0] and max(num(r, "commit_mb") for r in host) > 0:
            memory += f", commit max {max(num(r, 'commit_mb') for r in host):.0f} MB"
        if swap >= 0 and not windows_old:
            memory += f", swap max {swap:.0f} MB"
        say(memory)
        if windows_old:
            say("- (0.1.x on Windows wrote the commit charge into swap_mb; it is not paging and is ignored here.)")
        vram = [r for r in host if num(r, "vram_budget_mb", -1) > 0]
        over_budget = 0
        if vram:
            over_budget = sum(1 for r in vram if num(r, "vram_used_mb") > 0.95 * num(r, "vram_budget_mb"))
            say(f"- GPU memory: used max {max(num(r, 'vram_used_mb') for r in vram):.0f} MB of a {statistics.mean(num(r, 'vram_budget_mb') for r in vram):.0f} MB budget; "
                f"above 95% of the budget in {over_budget} of {len(vram)} seconds")
        flags = []
        if statistics.mean(steal) > 5:
            flags.append("high CPU steal: the host machine is oversold; other tenants take CPU time from this server")
        if sum(1 for t in throttled if t > 0) > len(host) * 0.05:
            flags.append("frequent cgroup throttling: the container's CPU quota is used up; the plan's CPU limit is the bottleneck")
        if quota and statistics.mean(cpu) > 90 * quota:
            flags.append(f"process CPU sits near the {quota:g}-core quota")
        if swap > 100 and not windows_old:
            flags.append("the process is swapping: memory is too small")
        low_memory = sum(1 for a in avail if 0 <= a < 1024)
        if low_memory >= 30:
            flags.append(f"less than 1 GB of RAM available in {low_memory} seconds: the machine is short of memory (Windows pages, Linux swaps or kills)")
        if vram and over_budget >= 10:
            flags.append("GPU memory at its budget: textures are dropped and streamed back, which stutters; lower texture quality or resolution")
        say("- **Flags:** " + ("; ".join(flags) if flags else "none (the host does not look starved; the work itself is the cost)"))
        say("")

    if net:
        say("## Network (per connection)")
        per = defaultdict(list)
        for row in net:
            per[row["player"]].append(row)
        for player, rows in per.items():
            say(f"- {player}: ping {statistics.mean(num(r, 'ping_ms') for r in rows):.0f} ms avg, out {statistics.mean(num(r, 'out_kbytes_s') for r in rows):.1f} KB/s "
                f"(cap {statistics.mean(num(r, 'net_speed_kbytes_s') for r in rows):.0f}), saturated {pct(sum(num(r, 'saturated') for r in rows), len(rows)):.0f}% of seconds, "
                f"lost out {sum(num(r, 'out_lost') for r in rows):.0f}")
        say("Saturation means more was queued to send than the connection's rate cap allowed: that is lag without a low tick rate.")
        say("")

    if snapshots:
        last = snapshots[-1]
        say(f"## Entities (last snapshot, {last.get('time_utc', '?')[:19]}Z)")
        say(f"- {last.get('actors')} actors, {last.get('actors_ticking')} with ticking enabled, {last.get('classes')} classes")
        for entry in last.get("top", [])[:15]:
            say(f"  - {entry['class']} ({entry['origin']}): {entry['count']} ({entry['ticking']} ticking)")
        say("")

    render_section(data, say)

    if marks:
        say("## Marks")
        for row in marks:
            say(f"- {row.get('time_utc', '?')[:19]}Z [{row.get('source')}] {row.get('text')}")
        say("")


RENDER_METRICS = [
    ("buildables_spawned", "buildings spawned"),
    ("buildables_destroyed", "buildings destroyed"),
    ("lw_adds", "lightweight instances added"),
    ("lw_removes", "lightweight instances removed"),
    ("lw_proxies", "lightweight proxies built"),
    ("lw_proxy_instances", "instances in lightweight proxies built"),
    ("lw_proxy_ms", "game-thread ms building lightweight proxies"),
    ("frozen_proxies", "frozen-item proxies built"),
    ("frozen_proxy_instances", "instances in frozen-item proxies built"),
    ("item_bucket_proxies", "item-bucket proxies built"),
    ("item_instances_uploaded", "conveyor items uploaded"),
    ("item_upload_ms", "ms uploading conveyor items"),
    ("other_proxies", "other instanced proxies built"),
]


def render_section(data, say):
    """Render-side load from buildings (TPRenderDiag): which counters move with the render thread's time."""
    render, frames = data.get("render") or [], data.get("frames") or []
    if not render or not has_render_times(frames):
        return
    by_second = {second_key(r.get("time_utc")): r for r in frames}
    pairs = [(num(by_second[second_key(r.get("time_utc"))], "rt_avg_ms"), r) for r in render if second_key(r.get("time_utc")) in by_second]
    if len(pairs) < 20:
        return
    say("## Render-side load from buildings")
    pairs.sort(key=lambda p: p[0])
    worst = pairs[-max(1, len(pairs) // 10):]
    middle = pairs[len(pairs) // 4: len(pairs) * 3 // 4]
    say(f"- {len(pairs)} seconds. Render thread: median {pairs[len(pairs) // 2][0]:.1f} ms per frame, slowest 10% of seconds from {worst[0][0]:.1f} ms.")
    say("")
    say("| per second | middle half of seconds | slowest 10% | correlation with render-thread ms |")
    say("|---|---:|---:|---:|")
    rt = [p[0] for p in pairs]
    for key, label in RENDER_METRICS:
        values = [num(p[1], key) for p in pairs]
        mid = statistics.mean(num(p[1], key) for p in middle) if middle else 0.0
        bad = statistics.mean(num(p[1], key) for p in worst)
        try:
            corr = statistics.correlation(rt, values) if len(set(values)) > 1 else 0.0
        except statistics.StatisticsError:
            corr = 0.0
        say(f"| {label} | {mid:,.1f} | {bad:,.1f} | {corr:+.2f} |")
    say("")
    say("A proxy is rebuilt whole, with every instance its component holds, whenever the component changes (the lightweight "
        "manager rebuilds after every removal). A counter that is far higher in the slowest seconds, with a clear positive "
        "correlation, is the likely render-thread load; correlation is not proof, so check it against a manual A/B test (Marks).")
    census = data.get("render_census") or []
    if census:
        last = census[-1]
        say("")
        say(f"- Last census ({last.get('time_utc', '?')[:19]}Z): {last.get('conveyors')} conveyors, {last.get('conveyors_significant')} drawing items, "
            f"{last.get('conveyors_with_frozen_items')} holding frozen items.")
        for name, cat in (last.get("categories") or {}).items():
            top = ", ".join(f"{t['mesh']} {t['instances']:,} in {t['components']}" for t in cat.get("top", [])[:4])
            say(f"  - {name}: {cat.get('components', 0):,} components, {cat.get('instances', 0):,} instances, up to {cat.get('max_per_component', 0):,} in one. {top}")
        say(f"  - console variables: {', '.join(f'{k} {v}' for k, v in (last.get('cvars') or {}).items())}")
    detail = data.get("render_detail") or []
    if detail:
        totals = defaultdict(lambda: [0.0, 0.0, 0.0, 0.0])
        for row in detail:
            if row.get("kind", "").startswith("proxy_"):
                t = totals[(row["kind"][6:], row["name"])]
                window = num(row, "window_s", 10.0)
                t[0] += num(row, "instances_per_s") * window
                t[1] += num(row, "count_per_s") * window
                t[2] += num(row, "adds_per_s") * window
                t[3] += num(row, "removes_per_s") * window
        say("- Meshes with the most instances rebuilt over the session (lower bounds: top rows per window only):")
        for (cat, mesh), (inst, proxies, adds, removes) in sorted(totals.items(), key=lambda kv: -kv[1][0])[:10]:
            say(f"  - {cat} {mesh}: {inst:,.0f} instances in {proxies:,.0f} proxy builds; {adds:,.0f} added, {removes:,.0f} removed")
    say("")


def second_key(time_utc):
    return (time_utc or "")[:19]  # "YYYY-MM-DDTHH:MM:SS"


def pair_report(server, game, say):
    """A server capture and a player's capture, second by second (both machines' clocks must be in sync)."""
    say("# Paired report: server and player")
    say("")
    s_frames = {second_key(r.get("time_utc")): r for r in server["frames"]}
    g_frames = {second_key(r.get("time_utc")): r for r in game["frames"]}
    common = sorted(set(s_frames) & set(g_frames))
    say(f"- Server: {os.path.basename(os.path.normpath(server['folder']))}; player: {os.path.basename(os.path.normpath(game['folder']))}; "
        f"{len(common)} seconds overlap.")
    if not common:
        say("- The captures do not overlap in time (or a clock is far off).")
        return
    target = target_rate(server["session"]) or 30
    server_hz = [num(s_frames[k], "tick_hz") for k in common]
    typical = statistics.median(server_hz)
    below_target = sum(1 for h in server_hz if h < 0.75 * target)
    say(f"- The server's typical tick rate over the overlap: {typical:.1f} Hz (target {target:g}); below 75% of the target in {pct(below_target, len(common)):.0f}% of seconds. "
        "A server that is slow all the time is felt by every player as rubber-banding and delayed actions, whatever their own frame rate.")
    say(f"- Below, the server counts as slow in a second when it had a hitch or ran below 80% of its own typical rate ({0.8 * typical:.1f} Hz), "
        "so the comparison still means something on a server that is always behind.")
    say("- Times are matched to the second, so both machines' clocks must be in sync (Windows and most Linux hosts sync them automatically); "
        "a match within one second either way is counted.")
    say("")

    def server_slow(key):
        row = s_frames.get(key)
        return bool(row) and (num(row, "tick_hz") < 0.8 * typical or num(row, "hitches") > 0)

    def neighbours(key):
        # The second itself and one either side, on the server's clock.
        from datetime import datetime, timedelta
        try:
            when = datetime.strptime(key, "%Y-%m-%dT%H:%M:%S")
        except ValueError:
            return [key]
        return [(when + timedelta(seconds=d)).strftime("%Y-%m-%dT%H:%M:%S") for d in (-1, 0, 1)]

    g_hitch_seconds = [k for k in common if num(g_frames[k], "hitches") > 0]
    with_server = [k for k in g_hitch_seconds if any(server_slow(n) for n in neighbours(k))]
    baseline = [k for k in common if any(server_slow(n) for n in neighbours(k))]
    say("## The player's hitches")
    say(f"- Seconds with a hitch on the player's side: {len(g_hitch_seconds)}; of these, the server was slow at the same time in {len(with_server)} "
        f"({pct(len(with_server), len(g_hitch_seconds)):.0f}%). By chance alone (the server's slow seconds, one second either way) that would be about "
        f"{pct(len(baseline), len(common)):.0f}%; a share well above that ties the player's hitches to the server.")
    say("- A hitch while the server is fine is the player's own PC (see the player's report for the cause); "
        "rubber-banding or delayed actions while the player's frame rate is fine point at the server or the network.")
    say("")
    slow_seconds = [k for k in common if server_slow(k)]
    say("## The server's slow seconds")
    if slow_seconds:
        fps = [num(g_frames[k], "tick_hz") for k in slow_seconds]
        say(f"- {len(slow_seconds)} slow server seconds; the player's frame rate in them: average {statistics.mean(fps):.0f} fps, lowest {min(fps):.0f}.")
        other = [num(g_frames[k], "tick_hz") for k in common if k not in set(slow_seconds)]
        if other:
            say(f"- In the other seconds the player averaged {statistics.mean(other):.0f} fps. "
                "A client's frame rate usually does not depend on the server's tick rate; a clear drop here points at a shared cause (for example both on one machine).")
    else:
        say("- None.")
    say("")
    worst = sorted(g_hitch_seconds, key=lambda k: -num(g_frames[k], "work_max_ms"))[:10]
    if worst:
        say("## Worst player hitch seconds")
        say("| second (UTC) | player worst frame ms | player fps | server Hz | server hitch |")
        say("|---|---:|---:|---:|---|")
        for key in worst:
            s_row = s_frames.get(key, {})
            say(f"| {key} | {num(g_frames[key], 'work_max_ms'):.0f} | {num(g_frames[key], 'tick_hz'):.0f} | {num(s_row, 'tick_hz'):.1f} | "
                f"{'yes' if num(s_row, 'hitches') > 0 else 'no'} |")
        say("")


def main():
    args = sys.argv[1:]
    if not args or args[0] in ("-h", "--help"):
        print(__doc__)
        return
    out_path = None
    if "--out" in args:
        index = args.index("--out")
        out_path = args[index + 1]
        del args[index:index + 2]
    pair_path = None
    if "--pair" in args:
        index = args.index("--pair")
        pair_path = args[index + 1]
        del args[index:index + 2]
    lines = []
    say = lines.append
    data = load_session(find_session(args[0]))
    if pair_path:
        other = load_session(find_session(pair_path))
        server, game = (data, other) if data["session"].get("role") == "server" else (other, data)
        pair_report(server, game, say)
    else:
        report(data, say)

    text = "\n".join(lines)
    print(text)
    if out_path:
        with open(out_path, "w", encoding="utf-8") as handle:
            handle.write(text + "\n")


if __name__ == "__main__":
    main()
