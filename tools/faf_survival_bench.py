#!/usr/bin/env python3
"""FAF 16-player Survival (5th Dimension v5) stress test and benchmark harness.

Reproduces a high-load FAF custom-map survival match headlessly (and optionally
captures a 1920x1080 offscreen render benchmark at a peak battle tick) without
modifying the user's FAF install or map vault.

Default scenario (matches extreme 16-player FAF Survival stress settings):
  - Map:        survival_5thdimension_16_player_v5.v0018
  - Armies:     16 x AIx: Turtle (turtlecheat, CheatMult=2.0, BuildMult=2.0)
                + scenario extra armies ARMY_SURVIVAL_ALLY, ARMY_SURVIVAL_ENEMY
  - Options:    opt_Survival_BuildTime = 0 (0:00)
                opt_Survival_EnemiesPerMinute = 128 ("128 (u gonna lose)")
                opt_Survival_WaveFrequency = 240 ("4:00 - Epic Waves" -> 8,192 units/wave)
                UnitCap = 1500 (per player; ARMY_SURVIVAL_ENEMY uncapped by map script)
                ShareUnitCap = allies, FogOfWar = explored, Share = ShareUntilDeath,
                CivilianAlliance = enemy, RevealCivilians = Yes, Victory = sandbox
  - Sim length: 3000 ticks (05:00 game time: Wave 1 @ 00:00 [8,192] + Wave 2 @ 04:00 [16,384])

Usage:
    tools/faf_survival_bench.py [opensupcom] [options]
    tools/faf_survival_bench.py --self-test

Exits:
    0   Benchmark ran and all health checks (and optional budgets) passed.
    1   Engine failed, health check failed, or optional budget exceeded.
    2   Invalid CLI arguments.
    77  Skipped (FAF install or custom survival map not present on this machine).
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from collections import Counter
from pathlib import Path
from typing import Any

SKIPPED = 77
DEFAULT_MAP_DIRNAME = "survival_5thdimension_16_player_v5.v0018"
DEFAULT_SCENARIO_VFS = (
    f"/maps/{DEFAULT_MAP_DIRNAME}/survival_5thdimension_16_player_v5_scenario.lua"
)
REALTIME_TICK_MS = 100.0  # +0 game speed = 10 sim ticks/second
TARGET_RENDER_MS = 16.667  # 60 FPS frame budget


def build_options_mod(
    mod_root: Path,
    *,
    build_time: int,
    epm: int,
    wave_freq: int,
    unit_cap: int,
    armies: int,
    cheat_mult: str,
    build_mult: str,
) -> Path:
    """Write a temporary OpenSupCom sim mod that injects exact survival options."""
    mod_dir = mod_root / "osc_survival_bench_opts"
    hook_dir = mod_dir / "hook" / "lua"
    hook_dir.mkdir(parents=True, exist_ok=True)

    mod_info = """\
name = 'OpenSupCom Survival Benchmark Options'
uid = 'osc-survival-bench-opts-0001'
version = 1
copyright = 'OpenSupCom'
description = 'Applies exact survival map and lobby options for reproducible benchmarking.'
author = 'OpenSupCom'
selectable = true
enabled = true
exclusive = false
ui_only = false
"""
    (mod_dir / "mod_info.lua").write_text(mod_info, encoding="utf-8")

    sim_init_hook = f"""\
-- Injected by tools/faf_survival_bench.py: apply exact survival map & game options
-- right before FAF BeginSession() executes ScenarioInfo.Env.OnPopulate/OnStart.
local _oscBenchOrigBeginSession = BeginSession

function BeginSession()
    ScenarioInfo.Options = ScenarioInfo.Options or {{}}
    local opts = ScenarioInfo.Options
    opts.opt_Survival_BuildTime = {build_time}
    opts.opt_Survival_EnemiesPerMinute = {epm}
    opts.opt_Survival_WaveFrequency = {wave_freq}
    opts.UnitCap = '{unit_cap}'
    opts.ShareUnitCap = 'allies'
    opts.FogOfWar = 'explored'
    opts.Share = 'ShareUntilDeath'
    opts.CivilianAlliance = 'enemy'
    opts.RevealCivilians = 'Yes'
    opts.Victory = 'sandbox'
    opts.CheatMult = '{cheat_mult}'
    opts.BuildMult = '{build_mult}'

    -- Apply per-army unit cap to player/AI armies (ARMY_SURVIVAL_ENEMY stays uncapped
    -- via SetIgnoreArmyUnitCap in the map script).
    for i = 1, {armies} do
        local armyName = 'ARMY_' .. tostring(i)
        if SetArmyUnitCap then
            pcall(SetArmyUnitCap, armyName, {unit_cap})
        end
    end

    LOG(string.format(
        '[survival-bench] Applied options: BuildTime=%s EPM=%s WaveFreq=%s UnitCap=%s Armies=%d Cheat=%s Build=%s',
        tostring(opts.opt_Survival_BuildTime),
        tostring(opts.opt_Survival_EnemiesPerMinute),
        tostring(opts.opt_Survival_WaveFrequency),
        tostring(opts.UnitCap),
        {armies},
        tostring(opts.CheatMult),
        tostring(opts.BuildMult)
    ))

    return _oscBenchOrigBeginSession()
end
"""
    (hook_dir / "simInit.lua").write_text(sim_init_hook, encoding="utf-8")
    return mod_dir


def resolve_opensupcom(given: str | None) -> Path | None:
    """Find the opensupcom executable."""
    if given:
        p = Path(given).expanduser()
        return p if p.is_file() else None

    repo_root = Path(__file__).resolve().parent.parent
    candidates = [
        repo_root / "build" / "linux-release" / "opensupcom",
        repo_root / "build" / "linux-release" / "src" / "opensupcom",
        repo_root / "build" / "opensupcom",
        Path.home() / "Applications" / "opensupcom" / "bin" / "opensupcom",
    ]
    for c in candidates:
        if c.is_file():
            return c
    found = shutil.which("opensupcom")
    return Path(found) if found else None


def find_survival_map(faf_dir: Path, explicit_map_dir: str | None) -> Path | None:
    """Locate the survival_5thdimension_16_player_v5.v0018 map directory on disk."""
    if explicit_map_dir:
        p = Path(explicit_map_dir).expanduser()
        if (p / "survival_5thdimension_16_player_v5_scenario.lua").is_file():
            return p
        return None

    vault_candidates = [
        Path.home()
        / "My Games"
        / "Gas Powered Games"
        / "Supreme Commander Forged Alliance"
        / "maps"
        / DEFAULT_MAP_DIRNAME,
        faf_dir
        / "user"
        / "My Games"
        / "Gas Powered Games"
        / "Supreme Commander Forged Alliance"
        / "maps"
        / DEFAULT_MAP_DIRNAME,
    ]
    for c in vault_candidates:
        if (c / "survival_5thdimension_16_player_v5_scenario.lua").is_file():
            return c
    return None


def analyze_log(log_text: str, expected_wave_units: int, armies: int) -> dict[str, Any]:
    """Extract survival health checks, unit progression, and warning/error tallies."""
    checks: dict[str, Any] = {
        "options_applied": "[survival-bench] Applied options:" in log_text,
        "on_populate": "Survival MOD: OnPopulate()" in log_text,
        "markers_ok": "CENTER(1)" in log_text and "PATHS(32)" in log_text and "SPAWN(32)" in log_text,
        "combat_started": "Survival MOD: Build state complete. Proceeding to combat state."
        in log_text,
        "calc_wave_units": None,
        "expected_wave_units": expected_wave_units,
        "wave_count_matches": False,
        "wave_updates": [],
        "ai_armies_created": 0,
        "tick_progress": [],
    }

    m_wave = re.search(r"=\s*(\d+)\s+Units Per Wave", log_text)
    if m_wave:
        actual = int(m_wave.group(1))
        checks["calc_wave_units"] = actual
        checks["wave_count_matches"] = actual == expected_wave_units

    checks["ai_armies_created"] = len(re.findall(r"OnCreateAI: AIPersonality:", log_text))
    checks["ai_count_ok"] = checks["ai_armies_created"] >= armies

    for m in re.finditer(r"Survival MOD: Updating wave table from ([^\n]+)", log_text):
        checks["wave_updates"].append(m.group(1).strip())

    for m in re.finditer(
        r"Tick (\d+): ([0-9.]+)s \| (\d+) units alive \| (\d+) vetted", log_text
    ):
        checks["tick_progress"].append(
            {
                "tick": int(m.group(1)),
                "game_s": float(m.group(2)),
                "units": int(m.group(3)),
                "vetted": int(m.group(4)),
            }
        )

    warnings: Counter[str] = Counter()
    errors: Counter[str] = Counter()
    known_faf_compat: Counter[str] = Counter()
    spike_log_lines = 0

    for line in log_text.splitlines():
        if "[warning]" in line:
            msg = line.split("[warning]", 1)[1].strip()
            if msg.startswith("[spike]"):
                spike_log_lines += 1
            elif (
                "table.deepcopy" in msg
                or "copying a table with a metatable" in msg
                or msg.startswith('"stack traceback:')
            ):
                known_faf_compat["table.deepcopy (EntityCategory table vs userdata)"] += 1
            elif "AddRestriction" in msg or "RemoveRestriction" in msg:
                known_faf_compat["ScenarioFramework/Game AddRestriction (EntityCategory)"] += 1
            elif "DDS parse failed" in msg:
                known_faf_compat["24-bit RGB DDS parse failed"] += 1
            elif "Preferences file is not found" in msg:
                known_faf_compat["/preferences VFS mount missing"] += 1
            else:
                key = re.sub(r"#[0-9]+", "#N", msg)[:120]
                warnings[key] += 1
        elif "[error]" in line:
            msg = line.split("[error]", 1)[1].strip()
            key = re.sub(r"#[0-9]+", "#N", msg)[:120]
            errors[key] += 1

    # Also catch FAF's non-fatal script warnings printed via INFO ("WARNING: ...")
    for line in log_text.splitlines():
        if "WARNING:" in line and "[warning]" not in line:
            if "Invalid category" in line:
                known_faf_compat["Invalid category (EntityCategory table vs userdata)"] += 1
            elif "deepcopy" in line:
                known_faf_compat["table.deepcopy (EntityCategory table vs userdata)"] += 1
            elif "Preferences file is not found" in line:
                known_faf_compat["/preferences VFS mount missing"] += 1

    checks["spike_log_lines"] = spike_log_lines
    checks["known_faf_compat"] = dict(known_faf_compat)
    checks["other_warnings_total"] = sum(warnings.values())
    checks["other_warnings_top"] = warnings.most_common(8)
    checks["errors_total"] = sum(errors.values())
    checks["errors_top"] = errors.most_common(8)
    return checks


def count_other_opensupcom_procs() -> list[str]:
    """Detect if another opensupcom instance is currently consuming CPU."""
    try:
        out = subprocess.check_output(
            ["ps", "-eo", "pid,pcpu,rss,comm"], text=True, stderr=subprocess.DEVNULL
        )
    except (OSError, subprocess.SubprocessError):
        return []
    found: list[str] = []
    my_pid = str(os.getpid())
    for line in out.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 4 and parts[3] == "opensupcom" and parts[0] != my_pid:
            found.append(f"PID {parts[0]} ({parts[1]}% CPU, {int(parts[2]) // 1024} MB RSS)")
    return found


def format_report(
    sim_report: dict[str, Any],
    log_checks: dict[str, Any],
    render_report: dict[str, Any] | None,
    baseline: dict[str, Any] | None,
    wall_s: float,
    contention: list[str],
    args: argparse.Namespace,
) -> str:
    """Render a clean human-readable performance and health report."""
    lines: list[str] = []
    t = sim_report.get("ticks", {})
    g = sim_report.get("game", {})
    mean_ms = float(t.get("mean_ms", 0.0))
    p50_ms = float(t.get("p50_ms", 0.0))
    p95_ms = float(t.get("p95_ms", 0.0))
    p99_ms = float(t.get("p99_ms", 0.0))
    max_ms = float(t.get("max_ms", 0.0))
    max_tick = t.get("max_tick", 0)
    ticks_n = int(t.get("ticks", 0))
    tps = (1000.0 / mean_ms) if mean_ms > 0 else 0.0
    sim_speed = tps / 10.0  # 10 tps = 1.0x (+0 real-time)
    spikes = sim_report.get("slow_ticks", [])
    spike_thresh = float(sim_report.get("spike_threshold_ms", REALTIME_TICK_MS))

    lines.append("=" * 78)
    lines.append("OpenSupCom FAF 16-Player Survival Benchmark (5th Dimension v5)")
    lines.append("=" * 78)
    lines.append(
        f"Build:       {sim_report.get('version', '?')} ({sim_report.get('build', '?')}, "
        f"{sim_report.get('build_type', '?')}) on {sim_report.get('os', '?')}"
    )
    lines.append(
        f"Scenario:    {args.armies}x {args.ai} | BuildTime={args.build_time}s | "
        f"EPM={args.epm} | WaveFreq={args.wave_freq}s "
        f"({log_checks['expected_wave_units']} units/wave) | UnitCap={args.unit_cap}"
    )
    lines.append(
        f"Run:         {ticks_n} ticks ({ticks_n / 10.0:.1f}s game time) | seed={args.seed} | "
        f"load={sim_report.get('load_s', 0.0):.2f}s | wall={wall_s:.2f}s"
    )
    if contention:
        lines.append(
            f"NOTE:        Concurrent opensupcom process detected ({', '.join(contention)}) — "
            "timings reflect shared CPU contention!"
        )

    lines.append("")
    lines.append("--- Simulation Smoothness (+0 real-time budget = 100.0 ms/tick = 10.0 tps) ---")
    verdict = "SMOOTH (faster than +0 real-time)" if mean_ms <= REALTIME_TICK_MS else "BELOW +0 REAL-TIME"
    if mean_ms <= REALTIME_TICK_MS and p95_ms > REALTIME_TICK_MS:
        verdict = "MEAN REAL-TIME, WITH SPIKES > 100ms"
    lines.append(f"Verdict:     {verdict} ({sim_speed:.2f}x real-time, {tps:.2f} tps)")
    lines.append(
        f"Tick ms:     mean={mean_ms:.2f} | p50={p50_ms:.2f} | p95={p95_ms:.2f} | "
        f"p99={p99_ms:.2f} | max={max_ms:.2f} (tick {max_tick})"
    )
    spike_cap = "+" if len(spikes) >= 256 else ""
    lines.append(
        f"Spikes:      {len(spikes)}{spike_cap} ticks > {spike_thresh:.0f} ms "
        f"({100.0 * len(spikes) / max(ticks_n, 1):.1f}%{spike_cap} of ticks)"
    )
    lines.append(
        f"World:       end_units={g.get('units', 0):,} | mean_units={sim_report.get('units_mean', 0.0):,.0f} | "
        f"entities={g.get('entities', 0):,} | peak_rss={sim_report.get('peak_memory_mb', 0.0):.1f} MB"
    )
    lines.append(
        f"Pathing:     searches={g.get('path_searches', 0):,} | "
        f"expansions={g.get('path_expansions', 0):,} | checksum={g.get('checksum', '?')}"
    )

    if baseline:
        bt = baseline.get("ticks", {})
        b_mean = float(bt.get("mean_ms", 0.0))
        b_p95 = float(bt.get("p95_ms", 0.0))
        b_p99 = float(bt.get("p99_ms", 0.0))
        b_rss = float(baseline.get("peak_memory_mb", 0.0))
        if b_mean > 0:
            lines.append("")
            lines.append(f"--- Comparison vs Baseline ({baseline.get('build', '?')}) ---")
            lines.append(
                f"mean_ms:     {b_mean:.2f} -> {mean_ms:.2f} ({100.0 * (mean_ms - b_mean) / b_mean:+.1f}%)"
            )
            if b_p95 > 0:
                lines.append(
                    f"p95_ms:      {b_p95:.2f} -> {p95_ms:.2f} ({100.0 * (p95_ms - b_p95) / b_p95:+.1f}%)"
                )
            if b_p99 > 0:
                lines.append(
                    f"p99_ms:      {b_p99:.2f} -> {p99_ms:.2f} ({100.0 * (p99_ms - b_p99) / b_p99:+.1f}%)"
                )
            if b_rss > 0:
                lines.append(
                    f"peak_rss_mb: {b_rss:.1f} -> {sim_report.get('peak_memory_mb', 0.0):.1f} "
                    f"({100.0 * (float(sim_report.get('peak_memory_mb', 0.0)) - b_rss) / b_rss:+.1f}%)"
                )

    windows = sim_report.get("windows", [])
    if windows:
        lines.append("")
        lines.append("--- Per-1000-Tick Progression (1000 ticks = 100s game time) ---")
        lines.append(
            f"{'Ticks':<14} {'Game Time':<14} {'Mean ms':>9} {'p50 ms':>9} "
            f"{'p95 ms':>9} {'p99 ms':>9} {'Max ms':>10} {'RT Speed':>9}"
        )
        for w in windows:
            ft = int(w.get("from_tick", 0))
            tt = int(w.get("to_tick", 0))
            wm = float(w.get("mean_ms", 0.0))
            rt = (100.0 / wm) if wm > 0 else 0.0
            gt = f"{ft/10.0:.0f}s-{tt/10.0:.0f}s"
            lines.append(
                f"{ft:>5}-{tt:<8} {gt:<14} "
                f"{wm:>9.2f} {float(w.get('p50_ms', 0.0)):>9.2f} "
                f"{float(w.get('p95_ms', 0.0)):>9.2f} {float(w.get('p99_ms', 0.0)):>9.2f} "
                f"{float(w.get('max_ms', 0.0)):>10.2f} {rt:>8.2f}x"
            )

    if log_checks["tick_progress"]:
        lines.append("")
        lines.append("--- Player AI Unit Progression (excludes ARMY_SURVIVAL_ENEMY wave units) ---")
        for tp in log_checks["tick_progress"]:
            lines.append(
                f"  tick {tp['tick']:>5} ({tp['game_s']:>5.1f}s): "
                f"{tp['units']:>6,} AI units alive | {tp['vetted']:>5,} vetted"
            )

    slowest = sim_report.get("slowest", [])[:8]
    if slowest:
        lines.append("")
        lines.append("--- Slowest Ticks (Wave Spawns / GC / Pathing Spikes) ---")
        top_str = ", ".join(f"tick {s['tick']} ({s['ms']:.1f}ms)" for s in slowest)
        lines.append(f"  {top_str}")
        spike_by_tick = {int(s["tick"]): s for s in spikes if "tick" in s}
        for s in slowest[:4]:
            st = spike_by_tick.get(int(s["tick"]))
            if st:
                top_z = ", ".join(
                    f"{z['name']}={z['self_us']/1000.0:.1f}ms"
                    for z in st.get("zones", [])[:3]
                )
                lines.append(
                    f"    tick {st['tick']:>5}: {st['ms']:>6.1f}ms | "
                    f"entities={st.get('entities', 0):,} threads={st.get('threads', 0):,} | {top_z}"
                )

    prof = sim_report.get("profile")
    if isinstance(prof, dict):
        zones = prof.get("zones", [])[:12]
        if zones:
            lines.append("")
            lines.append("--- Top C++ Profiler Zones (by self_ms/tick) ---")
            lines.append(f"{'Zone':<38} {'Self ms/tick':>13} {'Total ms':>11} {'Worst ms':>10} {'Calls':>10}")
            for z in zones:
                lines.append(
                    f"{str(z.get('name', '')):<38} "
                    f"{float(z.get('self_ms_per_tick', 0.0)):>13.3f} "
                    f"{float(z.get('total_ms', 0.0)):>11.1f} "
                    f"{float(z.get('worst_frame_ms', 0.0)):>10.2f} "
                    f"{int(z.get('calls', 0)):>10,}"
                )
        lua_top = prof.get("lua", [])[:8]
        if lua_top:
            lines.append("")
            lines.append("--- Top Lua Hotspots ---")
            for lf in lua_top:
                lines.append(
                    f"  {100.0 * float(lf.get('share', 0.0)):5.1f}%  "
                    f"({int(lf.get('samples', 0)):>7,} samples)  {lf.get('where', '')}"
                )
        ec_top = prof.get("engine_calls", [])[:8]
        if ec_top:
            lines.append("")
            lines.append("--- Top Lua -> C++ Engine Calls ---")
            for ec in ec_top:
                lines.append(
                    f"  {float(ec.get('ms', 0.0)):9.1f} ms  "
                    f"({int(ec.get('calls', 0)):>9,} calls)  {ec.get('name', '')}"
                )

    if render_report:
        lines.append("")
        lines.append("--- 1920x1080 Render Benchmark (60 FPS budget = 16.67 ms/frame) ---")
        rcpu = render_report.get("cpu", {})
        rgpu = render_report.get("gpu", {})
        rvram = render_report.get("vram_mb", {})
        rcmds = render_report.get("commands", {})
        rgame = render_report.get("game", {})
        rinfo = render_report.get("render", {})
        device = render_report.get("device", "?")
        cpu_m = float(rcpu.get("mean_ms", 0.0))
        cpu_p95 = float(rcpu.get("p95_ms", 0.0))
        cpu_p99 = float(rcpu.get("p99_ms", 0.0))
        cpu_max = float(rcpu.get("max_ms", 0.0))
        gpu_m = float(rgpu.get("mean_ms", 0.0)) if isinstance(rgpu, dict) else 0.0
        gpu_p95 = float(rgpu.get("p95_ms", 0.0)) if isinstance(rgpu, dict) else 0.0
        gpu_max = float(rgpu.get("max_ms", 0.0)) if isinstance(rgpu, dict) else 0.0
        frame_ms = max(cpu_m, gpu_m)
        fps = (1000.0 / frame_ms) if frame_ms > 0 else 0.0
        r_verdict = (
            "SMOOTH (>= 60 FPS)" if max(cpu_p95, gpu_p95) <= TARGET_RENDER_MS else "SUB-60 FPS SPIKES"
        )
        lines.append(
            f"Device:      {device} | {rinfo.get('width', '?')}x{rinfo.get('height', '?')} "
            f"({rinfo.get('frames', 0)} frames, scene={rinfo.get('scene', '?')}, "
            f"ticks {rgame.get('start_tick', '?')}->{rgame.get('end_tick', '?')})"
        )
        lines.append(f"Verdict:     {r_verdict} (~{fps:.0f} FPS @ mean frame time)")
        lines.append(
            f"CPU frame:   mean={cpu_m:.2f}ms | p50={float(rcpu.get('p50_ms', 0.0)):.2f}ms | "
            f"p95={cpu_p95:.2f}ms | p99={cpu_p99:.2f}ms | max={cpu_max:.2f}ms"
        )
        if isinstance(rgpu, dict) and rgpu:
            lines.append(
                f"GPU frame:   mean={gpu_m:.2f}ms | p50={float(rgpu.get('p50_ms', 0.0)):.2f}ms | "
                f"p95={gpu_p95:.2f}ms | max={gpu_max:.2f}ms"
            )
        if isinstance(rvram, dict) and rvram:
            lines.append(
                f"VRAM:        allocated_peak={float(rvram.get('allocated_peak', 0.0)):.1f} MB "
                f"(blocks={float(rvram.get('blocks_peak', 0.0)):.0f} MB)"
            )
        if isinstance(rcmds, dict) and rcmds:
            lines.append(
                f"Workload:    draws={float(rcmds.get('draws', {}).get('mean', 0.0)):.0f} "
                f"(max {float(rcmds.get('draws', {}).get('max', 0.0)):.0f}) | "
                f"instances={float(rcmds.get('instances', {}).get('mean', 0.0)):,.0f} "
                f"(max {float(rcmds.get('instances', {}).get('max', 0.0)):,.0f}) | "
                f"upload_waits={float(rcmds.get('upload_waits', {}).get('max', 0.0)):.0f}"
            )
        czones = render_report.get("cpu_zones", {})
        if isinstance(czones, dict) and czones:
            top_rz = sorted(
                czones.items(), key=lambda kv: float(kv[1].get("mean_ms", 0.0)), reverse=True
            )[:6]
            rz_str = ", ".join(
                f"{k}={float(v.get('mean_ms', 0.0)):.2f}ms (p95 {float(v.get('p95_ms', 0.0)):.2f}ms)"
                for k, v in top_rz
            )
            lines.append(f"Top zones:   {rz_str}")

    lines.append("")
    lines.append("--- Health Checks & Log Diagnostics ---")
    health_items = [
        ("Options injected", log_checks["options_applied"]),
        ("Survival OnPopulate", log_checks["on_populate"]),
        ("Survival markers (1/32/32)", log_checks["markers_ok"]),
        (
            f"Wave size = {log_checks['expected_wave_units']} (actual={log_checks['calc_wave_units']})",
            log_checks["wave_count_matches"],
        ),
        ("Combat state started", log_checks["combat_started"]),
        (
            f"AI brains created ({log_checks['ai_armies_created']}/{args.armies})",
            log_checks["ai_count_ok"],
        ),
    ]
    for label, ok in health_items:
        lines.append(f"  [{'PASS' if ok else 'FAIL'}] {label}")

    if log_checks["known_faf_compat"]:
        lines.append("  Known FAF compat warnings observed:")
        for k, cnt in sorted(log_checks["known_faf_compat"].items(), key=lambda x: -x[1]):
            lines.append(f"    - {cnt:>6}x  {k}")
    lines.append(
        f"  Other warnings: {log_checks['other_warnings_total']} | "
        f"Errors: {log_checks['errors_total']}"
    )
    for msg, cnt in log_checks["errors_top"]:
        lines.append(f"    [error] {cnt:>4}x  {msg}")
    for msg, cnt in log_checks["other_warnings_top"][:5]:
        lines.append(f"    [warn]  {cnt:>4}x  {msg}")
    lines.append("=" * 78)
    return "\n".join(lines)


def parse_args(argv: list[str]) -> argparse.Namespace:
    p = argparse.ArgumentParser(
        description="Benchmark OpenSupCom on FAF 16-player Survival 5th Dimension v5."
    )
    p.add_argument("opensupcom", nargs="?", help="Path to opensupcom binary (auto-detected if omitted).")
    p.add_argument("--faf", default=str(Path.home() / ".faforever"), help="Path to FAF data dir.")
    p.add_argument("--fa-path", default=None, help="Optional explicit Forged Alliance retail path.")
    p.add_argument("--map-dir", default=None, help="Optional override path for survival map folder.")
    p.add_argument("--ticks", type=int, default=3000, help="Sim ticks to run (default: 3000 = 05:00).")
    p.add_argument("--armies", type=int, default=16, help="Number of AI armies (default: 16).")
    p.add_argument("--ai", default="turtlecheat", help="AI personality (default: turtlecheat).")
    p.add_argument("--build-time", type=int, default=0, help="opt_Survival_BuildTime seconds (default: 0).")
    p.add_argument("--epm", type=int, default=128, help="opt_Survival_EnemiesPerMinute (default: 128).")
    p.add_argument("--wave-freq", type=int, default=240, help="opt_Survival_WaveFrequency seconds (default: 240).")
    p.add_argument("--unit-cap", type=int, default=1500, help="Per-army UnitCap (default: 1500).")
    p.add_argument("--cheat-mult", default="2.0", help="CheatMult option (default: 2.0).")
    p.add_argument("--build-mult", default="2.0", help="BuildMult option (default: 2.0).")
    p.add_argument("--seed", type=int, default=42, help="Deterministic RNG seed (default: 42).")
    p.add_argument("--out-dir", default=None, help="Directory to keep report JSONs, logs, and saves.")
    p.add_argument(
        "--render-at",
        type=int,
        default=0,
        help="If > 0, save at this tick and run a 1920x1080 --render-bench pass on the battle.",
    )
    p.add_argument("--no-profile", action="store_true", help="Disable --profile (slightly less overhead).")
    p.add_argument("--compare", default=None, help="Compare against a baseline --bench JSON file.")
    p.add_argument(
        "--max-mean-ms",
        type=float,
        default=None,
        help="Fail with exit 1 if mean tick ms exceeds this threshold (e.g. 100.0 for +0 real-time).",
    )
    p.add_argument(
        "--max-p95-ms",
        type=float,
        default=None,
        help="Fail with exit 1 if p95 tick ms exceeds this threshold.",
    )
    p.add_argument("--strict-warnings", action="store_true", help="Fail if any [error] lines appear.")
    p.add_argument("--self-test", action="store_true", help="Run unit self-test without FAF data.")
    return p.parse_args(argv)


def self_test() -> int:
    """Verify mod generation, log parsing, and report formatting offline."""
    with tempfile.TemporaryDirectory(prefix="osc_surv_selftest_") as td:
        mod_dir = build_options_mod(
            Path(td),
            build_time=0,
            epm=128,
            wave_freq=240,
            unit_cap=1500,
            armies=16,
            cheat_mult="2.0",
            build_mult="2.0",
        )
        assert (mod_dir / "mod_info.lua").is_file()
        hook_text = (mod_dir / "hook" / "lua" / "simInit.lua").read_text(encoding="utf-8")
        assert "opts.opt_Survival_EnemiesPerMinute = 128" in hook_text
        assert "opts.opt_Survival_WaveFrequency = 240" in hook_text
        assert "SetArmyUnitCap, armyName, 1500" in hook_text

    fake_log = "\n".join(
        [
            "[info] [survival-bench] Applied options: BuildTime=0 EPM=128 WaveFreq=240 UnitCap=1500",
            *["[info] * OnCreateAI: AIPersonality: (turtlecheat)"] * 16,
            "[info] ----- Survival MOD: OnPopulate()",
            "[info] ----- Survival MOD: Marker counts:     CENTER(1)     PATHS(32)     SPAWN(32)",
            "[info] ----- Survival MOD: CalcWaveCounts = ((128 EPM * 16 Players = 2048)) * ((240 Second Waves / 60 = 4)) = 8192 Units Per Wave",
            "[info] ----- Survival MOD: Build state complete. Proceeding to combat state.",
            "[info]   Tick 1000: 100.0s | 8342 units alive | 112 vetted | 0 sounds",
            "[warning] TextureCache: DDS parse failed",
            "WARNING: Invalid category in AddRestriction",
        ]
    )
    checks = analyze_log(fake_log, expected_wave_units=8192, armies=16)
    assert checks["options_applied"]
    assert checks["on_populate"]
    assert checks["markers_ok"]
    assert checks["wave_count_matches"]
    assert checks["combat_started"]
    assert checks["ai_count_ok"]
    assert checks["errors_total"] == 0
    assert checks["known_faf_compat"]["24-bit RGB DDS parse failed"] == 1
    assert checks["known_faf_compat"]["Invalid category (EntityCategory table vs userdata)"] == 1
    print("faf_survival_bench.py self-test: OK")
    return 0


def main(argv: list[str]) -> int:
    args = parse_args(argv)
    if args.self_test:
        return self_test()

    exe = resolve_opensupcom(args.opensupcom)
    if exe is None:
        print("error: opensupcom binary not found (pass path as positional arg)", file=sys.stderr)
        return 2

    faf_dir = Path(args.faf).expanduser()
    if not (faf_dir / "bin" / "init_faf.lua").is_file():
        print(f"skip: FAF install not found at {faf_dir}", file=sys.stderr)
        return SKIPPED

    map_dir = find_survival_map(faf_dir, args.map_dir)
    if map_dir is None:
        print(
            f"skip: custom map {DEFAULT_MAP_DIRNAME} not found in user vault "
            f"(pass --map-dir if stored elsewhere)",
            file=sys.stderr,
        )
        return SKIPPED

    expected_wave_units = int(round(args.epm * args.armies * (args.wave_freq / 60.0)))
    contention = count_other_opensupcom_procs()

    temp_ctx: tempfile.TemporaryDirectory[str] | None = None
    if args.out_dir:
        out_dir = Path(args.out_dir).expanduser().resolve()
        out_dir.mkdir(parents=True, exist_ok=True)
    else:
        temp_ctx = tempfile.TemporaryDirectory(prefix="osc_survival_bench_")
        out_dir = Path(temp_ctx.name)

    try:
        mod_dir = build_options_mod(
            out_dir,
            build_time=args.build_time,
            epm=args.epm,
            wave_freq=args.wave_freq,
            unit_cap=args.unit_cap,
            armies=args.armies,
            cheat_mult=args.cheat_mult,
            build_mult=args.build_mult,
        )
        bench_json = out_dir / "sim_bench.json"
        sim_log = out_dir / "sim_run.log"
        save_file = out_dir / f"survival_t{args.render_at}.oscsave"

        cmd = [
            str(exe),
            "--faf-data",
            str(faf_dir),
            "--map",
            DEFAULT_SCENARIO_VFS,
            "--ai-skirmish",
            "--ai-armies",
            str(args.armies),
            "--ai-personality",
            args.ai,
            "--mod",
            str(mod_dir),
            "--seed",
            str(args.seed),
            "--ticks",
            str(args.ticks),
            "--bench",
            str(bench_json),
            "--bench-scenario",
            f"faf-survival-5thdim-{args.armies}ai-epm{args.epm}-w{args.wave_freq}",
        ]
        if args.fa_path:
            cmd.extend(["--fa-path", str(Path(args.fa_path).expanduser())])
        if not args.no_profile:
            cmd.append("--profile")
        if args.render_at > 0:
            if args.render_at > args.ticks:
                print("error: --render-at cannot exceed --ticks", file=sys.stderr)
                return 2
            cmd.extend(["--save", str(save_file), "--save-at", str(args.render_at)])

        env = os.environ.copy()
        env.setdefault("OSC_SPIKE_THRESHOLD_MS", str(int(REALTIME_TICK_MS)))
        # Ensure we don't inherit Steam runtime libraries if launched from a mixed shell
        env.pop("LD_LIBRARY_PATH", None)
        env.pop("LD_PRELOAD", None)

        print(f"Running OpenSupCom survival benchmark ({args.ticks} ticks)...", flush=True)
        if contention:
            print(
                f"WARNING: Another opensupcom process is running ({', '.join(contention)}). "
                "Timings will reflect shared CPU load.",
                file=sys.stderr,
                flush=True,
            )

        t0 = time.monotonic()
        with sim_log.open("w", encoding="utf-8") as lf:
            proc = subprocess.run(cmd, stdout=lf, stderr=subprocess.STDOUT, env=env, check=False)
        wall_s = time.monotonic() - t0

        log_text = sim_log.read_text(encoding="utf-8", errors="replace")
        if proc.returncode != 0 or not bench_json.is_file():
            print(f"FAIL: opensupcom exited {proc.returncode} (log: {sim_log})", file=sys.stderr)
            tail = "\n".join(log_text.splitlines()[-40:])
            print(tail, file=sys.stderr)
            return 1

        sim_report = json.loads(bench_json.read_text(encoding="utf-8"))
        log_checks = analyze_log(log_text, expected_wave_units=expected_wave_units, armies=args.armies)

        render_report: dict[str, Any] | None = None
        if args.render_at > 0 and save_file.is_file():
            render_json = out_dir / "render_bench.json"
            render_log = out_dir / "render_run.log"
            rcmd = [
                str(exe),
                "--faf-data",
                str(faf_dir),
                "--mod",
                str(mod_dir),
                "--load",
                str(save_file),
                "--render-bench",
                str(render_json),
            ]
            if args.fa_path:
                rcmd.extend(["--fa-path", str(Path(args.fa_path).expanduser())])
            print(f"Running 1920x1080 render benchmark on tick {args.render_at} save...", flush=True)
            with render_log.open("w", encoding="utf-8") as rlf:
                rproc = subprocess.run(rcmd, stdout=rlf, stderr=subprocess.STDOUT, env=env, check=False)
            if rproc.returncode == 0 and render_json.is_file():
                render_report = json.loads(render_json.read_text(encoding="utf-8"))
            else:
                print(
                    f"WARNING: --render-bench exited {rproc.returncode} (log: {render_log})",
                    file=sys.stderr,
                )

        baseline: dict[str, Any] | None = None
        if args.compare:
            baseline = json.loads(Path(args.compare).expanduser().read_text(encoding="utf-8"))

        summary = {
            "sim": sim_report,
            "render": render_report,
            "checks": log_checks,
            "wall_s": wall_s,
            "contention": contention,
            "settings": {
                "armies": args.armies,
                "ai": args.ai,
                "build_time": args.build_time,
                "epm": args.epm,
                "wave_freq": args.wave_freq,
                "unit_cap": args.unit_cap,
                "expected_wave_units": expected_wave_units,
                "ticks": args.ticks,
                "seed": args.seed,
            },
        }
        (out_dir / "summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")

        report_text = format_report(
            sim_report, log_checks, render_report, baseline, wall_s, contention, args
        )
        print(report_text)
        if args.out_dir:
            print(f"Artifacts written to: {out_dir}")

        failed = False
        for req in ("options_applied", "on_populate", "markers_ok", "wave_count_matches", "combat_started", "ai_count_ok"):
            if not log_checks[req]:
                print(f"FAIL: health check '{req}' failed", file=sys.stderr)
                failed = True

        tstats = sim_report.get("ticks", {})
        if args.max_mean_ms is not None and float(tstats.get("mean_ms", 0.0)) > args.max_mean_ms:
            print(
                f"FAIL: mean_ms {tstats.get('mean_ms'):.2f} > budget {args.max_mean_ms:.2f}",
                file=sys.stderr,
            )
            failed = True
        if args.max_p95_ms is not None and float(tstats.get("p95_ms", 0.0)) > args.max_p95_ms:
            print(
                f"FAIL: p95_ms {tstats.get('p95_ms'):.2f} > budget {args.max_p95_ms:.2f}",
                file=sys.stderr,
            )
            failed = True
        if args.strict_warnings and log_checks["errors_total"] > 0:
            print(f"FAIL: {log_checks['errors_total']} engine errors logged", file=sys.stderr)
            failed = True

        return 1 if failed else 0
    finally:
        if temp_ctx is not None:
            temp_ctx.cleanup()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
