"""Retail's LAN lobby, played to a game by two processes (M218c).

CTest: data.lan_game. One process hosts retail's lobby (lobby.lua) on
<port>; the other joins it once it listens. Each readies its slot, the host
presses Launch, retail counts down, and the game each launches plays in
lockstep over the lobby's connections to tick 100 with no desync, each
process as its own slot's army. Offscreen, each in a user folder of its
own; any script error fails it.

With --slow <host|joiner> that side, once its lobby is up, runs a quarter
of the time (stopped and continued in turn, as a slow machine): its partner
draws many more frames a tick than it does, and both must still play the
game through.

Usage:
    lan_game.py <opensupcom> <port> [--slow host|joiner] [-- extra args for both...]

Exits 77 (skipped) when the game has no data to run on.
"""

from __future__ import annotations

import os
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

TIMEOUT_SECONDS = 600
PARTNER_GRACE_SECONDS = 30
SKIPPED = 77
SLOW_FROM = "=== LAN game test"
SLOW_RUN_SECONDS = 0.1
SLOW_STOP_SECONDS = 0.3


def report(name: str, log: Path, code: int | None) -> None:
    print(f"{name}: exit {code}")
    lines = log.read_text(errors="replace").splitlines()
    marked = [line for line in lines if "[PASS]" in line or "[FAIL]" in line]
    for line in marked:
        print(f"  {line}")
    if code != 0:
        print("  --- the last lines of its log ---")
        for line in lines[-40:]:
            print(f"  {line}")


def wait_for(procs: dict[str, subprocess.Popen[bytes]]) -> dict[str, int | None]:
    """Each process's exit code. One that fails stops the other soon after
    (it would wait out its own limit for a partner that's gone)."""
    deadline = time.monotonic() + TIMEOUT_SECONDS
    failed_at: float | None = None
    while time.monotonic() < deadline:
        codes = {name: proc.poll() for name, proc in procs.items()}
        if all(code is not None for code in codes.values()):
            return codes
        if failed_at is None and any(code not in (None, 0) for code in codes.values()):
            failed_at = time.monotonic()
        if failed_at is not None and time.monotonic() - failed_at > PARTNER_GRACE_SECONDS:
            break
        time.sleep(0.5)
    else:
        print(f"lan_game: timed out after {TIMEOUT_SECONDS}s")
    for proc in procs.values():
        if proc.poll() is None:
            proc.kill()
    return {name: proc.wait() for name, proc in procs.items()}


def throttle(proc: subprocess.Popen[bytes], log: Path, done: threading.Event) -> None:
    """Once `log` says its lobby is up, stop and continue `proc` in turn
    until it exits or `done` is set."""
    while SLOW_FROM not in log.read_text(errors="replace"):
        if done.wait(0.5) or proc.poll() is not None:
            return
    try:
        while not done.wait(SLOW_RUN_SECONDS) and proc.poll() is None:
            os.kill(proc.pid, signal.SIGSTOP)
            try:
                time.sleep(SLOW_STOP_SECONDS)
            finally:
                os.kill(proc.pid, signal.SIGCONT)
    except ProcessLookupError:
        pass


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print(__doc__, file=sys.stderr)
        return 2
    exe, port = argv[0], argv[1]
    extra = argv[argv.index("--") + 1 :] if "--" in argv else []
    options = argv[2 : argv.index("--")] if "--" in argv else argv[2:]
    slow = options[options.index("--slow") + 1] if "--slow" in options else None
    with tempfile.TemporaryDirectory(prefix="osc-lan-game-") as tmp:
        root = Path(tmp)
        runs = {
            "host": ["--lan-game-host"],
            "joiner": ["--lan-game-join", "127.0.0.1"],
        }
        procs: dict[str, subprocess.Popen[bytes]] = {}
        logs: dict[str, Path] = {}
        for name, role in runs.items():
            user_dir = root / name
            user_dir.mkdir()
            logs[name] = root / f"{name}.log"
            with logs[name].open("wb") as out:
                procs[name] = subprocess.Popen(
                    [exe, "--user-dir", str(user_dir), *role, "--mp-port", port, *extra],
                    stdout=out,
                    stderr=subprocess.STDOUT,
                )
        done = threading.Event()
        slowing = None
        if slow is not None:
            slowing = threading.Thread(
                target=throttle, args=(procs[slow], logs[slow], done), daemon=True
            )
            slowing.start()
        codes = wait_for(procs)
        done.set()
        if slowing is not None:
            slowing.join()
        if all(code == SKIPPED for code in codes.values()):
            print("no game data: skipped")
            return SKIPPED
        for name in runs:
            report(name, logs[name], codes.get(name))
        return 0 if all(code == 0 for code in codes.values()) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
